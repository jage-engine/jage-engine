// What a start says of the programs and libraries the engine did not bring (manual 07, "The shaders an engine brings").
#include <cstdio>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "jage/build/start_set.hpp"
#include "jage/platform/file.hpp"
#include "jage/player/start_shaders.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/rhi/metal_set.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace p = jage::platform;
namespace pl = jage::player;
namespace r = jage::rhi;

namespace {

struct ShippedFolder {
    std::string before = jage::shaders::shipped_directory();
    explicit ShippedFolder(const std::string& folder) { jage::shaders::set_shipped_directory(folder); }
    ~ShippedFolder() { jage::shaders::set_shipped_directory(before); }
    ShippedFolder(const ShippedFolder&) = delete;
    ShippedFolder& operator=(const ShippedFolder&) = delete;
};

b::StartSet metal_set(std::size_t programs, std::size_t libraries) {
    b::StartSet s;
    s.target = "metal";
    s.programs = programs;
    s.libraries = libraries;
    s.devices = {"Test device"};
    if (libraries != programs) {
        s.missing = "the engine was built without the toolchain";
        s.cure = "run this command";
    }
    return s;
}

}  // namespace

JAGE_TEST(start_shaders, the_engines_file_reads_back_and_its_line_counts_what_is_missing) {
    const jage::test::TempDir dir("start-set");
    const std::string file = p::join(dir.path(), b::kStartSetFile);
    const b::StartSet made = metal_set(300, 12);
    b::StartSet read;
    std::string why;
    JAGE_CHECK(!b::read_start_set(dir.path(), read, &why) && why.find(file) != std::string::npos);
    JAGE_CHECK(p::write_text(file, b::start_set_text(made)) && b::read_start_set(dir.path(), read, &why));
    JAGE_CHECK(read.programs == 300 && read.libraries == 12 && read.devices == made.devices && read.missing == made.missing && read.cure == made.cure);
    const std::string line = b::start_set_line(read);
    JAGE_CHECK(line.find("300 shaders") != std::string::npos && line.find("12 of them as a Metal library") != std::string::npos && line.find(made.missing + " (run this command)") != std::string::npos);
    JAGE_CHECK(b::start_set_line(metal_set(300, 300)).ends_with("each as a Metal library"));
}

// One capability changed: the line counts the programs this machine compiled and names that capability and the device the engine knows.
JAGE_TEST(start_shaders, a_device_with_another_capability_is_named_with_the_count) {
    const jage::test::TempDir dir("start-line");
    const ShippedFolder shipped(dir.path());
    JAGE_CHECK(p::write_text(p::join(dir.path(), b::kStartSetFile), b::start_set_text(metal_set(300, 300))));
    for (const r::ShaderCode code : {r::ShaderCode::Metal, r::ShaderCode::Dxil, r::ShaderCode::Spirv}) {
        std::vector<r::DeviceTable> tables;
        std::string error;
        JAGE_CHECK(r::engine_device_tables(code, tables, error) && !tables.empty());
        if (tables.empty()) continue;
        r::DeviceTable table = tables.front();
        r::DeviceDesc dd;
        dd.prefer_native = false;
        dd.table = &table;
        {
            const std::unique_ptr<r::Device> same = r::create_device(dd);
            JAGE_CHECK(same != nullptr && pl::own_programs_line(0, *same).empty());
            if (same != nullptr) JAGE_CHECK(pl::own_programs_line(1, *same).find("1 shader of this start was compiled on this machine: this project's materials") == 0);
        }
        table.capabilities.max_texture_layers = 1;
        const std::unique_ptr<r::Device> other = r::create_device(dd);
        JAGE_CHECK(other != nullptr);
        if (other == nullptr) continue;
        const std::string line = pl::own_programs_line(7, *other);
        std::printf("    %s\n", line.c_str());
        JAGE_CHECK(line.starts_with("7 shaders of this start were compiled on this machine: this device is another than ") && line.find("max_texture_layers 1 instead of ") != std::string::npos);
    }
}

// A folder given to the step may hold a person's files: only entries of earlier runs go, by their name, and no link.
JAGE_TEST(start_shaders, only_the_entries_of_earlier_runs_are_removed) {
    const jage::test::TempDir dir("start-old");
    const auto at = [&](const std::string& name) { return p::join(dir.path(), name); };
    const std::string kept = "0123456789abcdef.bin", old = "fedcba9876543210.bin", folder = "00000000000000aa.bin", link = "00000000000000bb.bin";
    const std::vector<std::string> others{"save.bin", "0123456789ABCDE0.bin", "0123456789abcde.bin", "0123456789abcdef0.bin", "0123456789abcdeg.bin", "fedcba9876543210.dat"};
    for (const std::string& name : others) JAGE_CHECK(p::write_text(at(name), "mine"));
    JAGE_CHECK(p::write_text(at(kept), "x") && p::write_text(at(old), "x") && p::create_directories(at(folder)));
    const bool linked = p::create_symlink(at("save.bin"), at(link));  // Windows makes one only with the right to
    std::string error;
    JAGE_CHECK(pl::remove_old_programs(dir.path(), {kept}, error));
    JAGE_CHECK(p::exists(at(kept)) && !p::exists(at(old)) && p::exists(at(folder)));
    for (const std::string& name : others) JAGE_CHECK(p::exists(at(name)));
    if (linked) JAGE_CHECK(p::is_link(at(link)) && p::remove_file(at(link)));
}

JAGE_TEST(start_shaders, a_folder_with_a_file_of_somebody_else_or_given_twice_is_refused) {
    const jage::test::TempDir dir("start-folders");
    const std::string out = p::join(dir.path(), "out"), cache = p::join(dir.path(), "cache"), metal = p::join(dir.path(), "metal"), set = p::join(dir.path(), "set");
    JAGE_CHECK(pl::start_folders_refusal({out, cache, metal, set}).empty());  // none of them is there yet
    JAGE_CHECK(!pl::start_folders_refusal({out, p::join(dir.path(), "./out"), {}, {}}).empty() && !pl::start_folders_refusal({out, cache, metal, metal}).empty());
    for (const std::string& folder : {out, cache, metal, set}) JAGE_CHECK(p::create_directories(folder));
    const std::string start = p::join(out, b::kStartSetFile), libraries = p::join(metal, r::kMetalSetFile);
    JAGE_CHECK(p::write_text(start, b::start_set_text(metal_set(3, 3))) && p::write_text(libraries, "{\"format\": \"jage-metal-libraries\"}"));
    JAGE_CHECK(pl::start_folders_refusal({out, cache, metal, set}).empty());
    JAGE_CHECK(p::write_text(libraries, "{\"level\": 3}") && pl::start_folders_refusal({out, cache, metal, set}).find(libraries) == 0);
    JAGE_CHECK(p::write_text(start, "{\"level\": 3}") && pl::start_folders_refusal({out, cache, metal, set}).find(start) == 0);
}
