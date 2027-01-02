// Device tables and the engine's Metal libraries (manual 08, "Device tables"; manual 28, "Metal libraries").
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/rhi/device_table.hpp"
#include "jage/rhi/metal_set.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/test/test.hpp"

namespace p = jage::platform;
namespace r = jage::rhi;

namespace {

constexpr r::ShaderCode kCodes[] = {r::ShaderCode::Metal, r::ShaderCode::Dxil, r::ShaderCode::Spirv};

std::unique_ptr<r::Device> null_device(const r::DeviceTable& table) {
    r::DeviceDesc dd;
    dd.prefer_native = false;
    dd.table = &table;
    return r::create_device(dd);
}

std::span<const std::uint8_t> bytes_of(const std::string& s) { return {reinterpret_cast<const std::uint8_t*>(s.data()), s.size()}; }

}  // namespace

// The engine brings the programs of a start for these devices: one table at least for each shader code a desktop runs, and the file as the writer writes it.
JAGE_TEST(device_table, the_engine_names_a_device_for_every_desktop_shader_code) {
    std::vector<r::DeviceTable> all;
    std::string error;
    JAGE_CHECK(r::parse_device_tables(r::engine_device_tables_text(), all, error) && r::device_tables_text(all) == r::engine_device_tables_text());
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    for (const r::ShaderCode code : kCodes) {
        std::vector<r::DeviceTable> of;
        JAGE_CHECK(r::engine_device_tables(code, of, error) && !of.empty());
        for (const r::DeviceTable& t : of) JAGE_CHECK(t.capabilities.shader_code == code && t.date.size() == 10 && !t.capabilities.device_name.empty());
    }
}

// A null device made with a table answers as the device it was read from; one capability less is named, and nothing else.
JAGE_TEST(device_table, a_null_device_answers_as_its_table_and_one_missing_capability_is_named) {
    for (const r::ShaderCode code : kCodes) {
        std::vector<r::DeviceTable> tables;
        std::string error;
        JAGE_CHECK(r::engine_device_tables(code, tables, error) && !tables.empty());
        if (tables.empty()) continue;
        const r::DeviceTable& table = tables.front();
        const std::unique_ptr<r::Device> device = null_device(table);
        JAGE_CHECK(device != nullptr);
        if (device == nullptr) continue;
        const r::TableMatch same = r::closest_table(tables, r::device_table(*device, table.date));
        for (const std::string& d : same.differences) std::printf("    %s: %s\n", same.device.c_str(), d.c_str());
        JAGE_CHECK(same.device == table.capabilities.device_name && same.differences.empty());

        r::DeviceTable less = table;
        less.capabilities.max_texture_layers = 1;
        less.usages[static_cast<std::size_t>(r::Format::RGBA16Float)] &= ~static_cast<std::uint32_t>(r::TextureUsage::Storage);
        const std::vector<std::string> named = r::table_differences(table, less);
        JAGE_CHECK(named.size() == 2 && named[0] == "max_texture_layers 1 instead of " + std::to_string(table.capabilities.max_texture_layers) && named[1] == std::string(r::format_name(r::Format::RGBA16Float)) + " not written by shaders");
        JAGE_CHECK(r::table_differences(less, table).size() == 1);  // a larger limit asks for no other program
    }
}

JAGE_TEST(device_table, a_copy_route_survives_the_table_without_changing_program_selection) {
    std::vector<r::DeviceTable> tables;
    std::string error;
    JAGE_CHECK(r::engine_device_tables(r::ShaderCode::Spirv, tables, error) && !tables.empty());
    if (tables.empty()) return;
    auto measured = tables.front();
    measured.copy_report = true;
    measured.capabilities.async_copy = true;
    measured.capabilities.copy_queue_family = 7;
    measured.capabilities.copy_whole_mips = true;
    r::DeviceTable read;
    JAGE_CHECK(r::read_device_table(r::device_table_json(measured), read, error));
    JAGE_CHECK(read.capabilities.async_copy && read.capabilities.copy_queue_family == 7 && read.capabilities.copy_whole_mips);
    JAGE_CHECK(r::table_differences(read, tables.front()).empty() && r::table_differences(tables.front(), read).empty());
}

JAGE_TEST(device_table, a_census_file_selects_one_table_for_the_host_and_preserves_every_format) {
    std::vector<r::DeviceTable> tables;
    std::string error;
    if (!r::parse_device_tables(r::engine_device_tables_text(), tables, error)) { JAGE_CHECK(false); return; }
    const jage::test::TempDir dir("rhi-census-table");
    const auto file = p::join(dir.path(), "sample.json");
    r::DeviceTable read;
    for (auto& table : tables) {
        if (table.capabilities.backend != r::native_backend()) continue;
        JAGE_CHECK(r::census_device_table(table.capabilities.device_name, read, error));
        table.capabilities.device_name = "Declared";
        table.capabilities.texture_gather = !table.capabilities.texture_gather;
        table.usages[static_cast<std::size_t>(r::Format::RGBA16Float)] = 0;
        JAGE_CHECK(p::write_text(file, r::device_tables_text(std::span(&table, 1))));
        JAGE_CHECK(r::census_device_table(file, read, error));
        JAGE_CHECK(r::device_tables_text(std::span(&read, 1)) == r::device_tables_text(std::span(&table, 1)));
        auto device = null_device(read);
        JAGE_CHECK(device && r::table_differences(table, r::device_table(*device, {})).empty());
        const r::DeviceTable ambiguous[] = {table, table};
        JAGE_CHECK(p::write_text(file, r::device_tables_text(ambiguous)) && !r::census_device_table(file, read, error) && error.contains("found 2"));
        break;
    }
    JAGE_CHECK(p::write_text(file, r::device_tables_text({})) && !r::census_device_table(file, read, error) && error.contains("found 0"));
    JAGE_CHECK(p::write_text(file, "[]") && !r::census_device_table(file, read, error) && error.contains("JSON"));
}

JAGE_TEST(device_table, a_name_no_table_knows_is_refused) {
    std::vector<r::DeviceTable> tables;
    std::string error;
    JAGE_CHECK(!r::parse_device_tables(R"({"format": "jage-device-tables", "version": 1, "tables": [{"device": "Test device", "date": "2026-12-26", "driver": "1", "backend": "vulkan",
        "shader_code": "spirv", "capabilities": {"no_such": true}, "formats": {}}]})", tables, error));
    JAGE_CHECK(error.find("no_such") != std::string::npos);
}

// A library lies under its text's key; another text, another compiler and a damaged store give none, so the system compiles the text.
JAGE_TEST(metal_set, the_engines_library_of_a_text_and_none_from_a_damaged_store) {
    const jage::test::TempDir dir("rhi-metal-set");
    const std::string text = "fragment float4 fsMain() { return 1; }\n", other = "fragment float4 fsMain() { return 2; }\n", identity = "Apple metal version 1 (stand-in)";
    std::vector<std::uint8_t> library(64, 7);
    const std::uint64_t size = library.size();
    std::memcpy(library.data(), "MTLB", 4);
    std::memcpy(library.data() + 16, &size, sizeof size);
    const std::vector<std::string> arguments = r::metal_compile_arguments(r::metal_minimum_system());
    r::MetalSet set;
    set.identity = identity;
    set.store_bytes = library.size();
    set.store_hash = jage::core::sha256(library);
    set.libraries.emplace(r::metal_library_key(identity, arguments, bytes_of(text)), r::MetalSetLibrary{jage::core::sha256(library), {jage::core::ChunkRange{0, 64}}});
    JAGE_CHECK(p::write_text(p::join(dir.path(), r::kMetalSetFile), r::metal_set_text(set)) && p::write_file(p::join(dir.path(), r::kMetalSetStore), library));
    struct Folder {
        explicit Folder(const std::string& to) { r::set_metal_set_folder(to); }
        ~Folder() { r::set_metal_set_folder({}); }
    } const folder(dir.path());
    std::vector<std::uint8_t> found;
    r::MetalSetLibraries whole;
    JAGE_CHECK(whole.find(bytes_of(text), found) && found == library);
    JAGE_CHECK(!whole.find(bytes_of(other), found));
    JAGE_CHECK(r::metal_library_key(identity, arguments, bytes_of(text)) != r::metal_library_key(identity + "0", arguments, bytes_of(text)));

    std::vector<std::uint8_t> flipped = library;
    flipped[40] ^= 0x04;
    JAGE_CHECK(p::write_file(p::join(dir.path(), r::kMetalSetStore), flipped));
    r::MetalSetLibraries damaged;
    JAGE_CHECK(!damaged.find(bytes_of(text), found) && !damaged.find(bytes_of(text), found));
    JAGE_CHECK(p::remove_file(p::join(dir.path(), r::kMetalSetFile)));
    r::MetalSetLibraries none;
    JAGE_CHECK(!none.find(bytes_of(text), found));
}
