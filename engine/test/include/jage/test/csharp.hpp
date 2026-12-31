#pragma once
#include <source_location>
#include <string>
#include <string_view>

#include "jage/scripting/host.hpp"
#include "jage/test/test.hpp"

namespace jage::test {

// For a test that runs C#: CoreCLR is hosted by this build. False under require_csharp's rule (jage/test/test.hpp): the test has failed or counts as skipped.
[[nodiscard]] inline bool require_csharp(std::source_location where = std::source_location::current()) {
    return require_csharp(scripting::clr_available(), "this build hosts no CoreCLR", where);
}

// For a test that compiles C#: the engine's toolchain beside the runtime, in `out`.
[[nodiscard]] inline bool require_csharp(scripting::Toolchain& out, std::source_location where = std::source_location::current()) {
    if (!require_csharp(where)) return false;
    std::string why;
    const bool found = scripting::find_toolchain(out, why);
    return require_csharp(found, why, where);
}

// For a test that loads an assembly the C# build leaves beside the engine's: its path in `out`.
[[nodiscard]] inline bool require_csharp_file(std::string_view name, std::string& out, std::source_location where = std::source_location::current()) {
    if (!require_csharp(where)) return false;
    out = scripting::find_script_file(name);
    return require_csharp(!out.empty(), "no " + std::string(name) + " beside this program or in the C# build's folder", where);
}

}  // namespace jage::test
