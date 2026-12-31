// Where a game's C# declares its component types (manual 22, "Where a component is declared").
#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace jage::scripting {

struct ComponentSource {
    std::string type;  // the component's schema name
    std::string file;  // below the project folder, with /
    int line = 0;      // of the struct's name
};

// The components one C# text declares, `file` left empty. A name given as an expression other than a literal or nameof is left out.
[[nodiscard]] std::vector<ComponentSource> declared_components(std::string_view source);
// What the project's last script build found, sorted by type; empty before the first. A type of the engine or of a package is in none.
[[nodiscard]] std::vector<ComponentSource> component_sources(std::string_view project);
// The script build's step: reads the files named in the compile lists of `lists_dir` and writes <project>/cache/code/components.txt.
[[nodiscard]] bool write_component_sources(const std::string& project, const std::string& lists_dir, std::string& error);

}  // namespace jage::scripting
