// A dependency's .NET metadata as the NativeAOT entry reads it: read_assembly_imports on any bytes returns a type and the P/Invoke modules or false.
#include <algorithm>
#include <string>
#include <string_view>

#include "fuzz.hpp"
#include "jage/build/build.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::build::AssemblyImports imports;
    if (!jage::build::read_assembly_imports(input, imports)) {
        JAGE_FUZZ_REQUIRE(imports.type.empty() && imports.modules.empty());
        return 0;
    }
    for (const char c : imports.type)
        JAGE_FUZZ_REQUIRE(static_cast<unsigned char>(c) >= 0x80 || std::string_view("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.<,>").find(c) != std::string_view::npos);
    // what the generated entry writes: ASCII, each part with '@'
    const std::string reference = jage::build::assembly_type_reference(imports.type);
    JAGE_FUZZ_REQUIRE(imports.type.empty() || reference.front() == '@');
    for (const char c : reference) JAGE_FUZZ_REQUIRE(static_cast<unsigned char>(c) < 0x80);
    const std::size_t generic = imports.type.find('<');
    JAGE_FUZZ_REQUIRE(generic == std::string::npos || imports.type.find_first_not_of(",", generic + 1) == imports.type.size() - 1);
    for (std::size_t i = 0; i < imports.modules.size(); ++i) {
        JAGE_FUZZ_REQUIRE(!imports.modules[i].empty() && imports.modules[i].size() <= jage::build::kMaxMetadataString);
        JAGE_FUZZ_REQUIRE(std::find(imports.modules.begin() + static_cast<std::ptrdiff_t>(i) + 1, imports.modules.end(), imports.modules[i]) == imports.modules.end());
    }
    return 0;
}

}  // namespace

JAGE_FUZZ_HARNESS(build_assembly_imports, run, nullptr);
