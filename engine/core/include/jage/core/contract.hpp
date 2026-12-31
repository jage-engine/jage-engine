#pragma once
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace jage::core {

// The contract between the CLI and the programs that read it, one number for the whole CLI (manual 02, "The tool contract").
struct ToolContract {
    int major;
    int minor;
};
// cmake/JageContract.cmake reads this line for engine.json: keep its form
inline constexpr ToolContract kToolContract{1, 23};

// One shape file of cli/contract/v<major>/, compiled in.
struct ContractShape {
    std::string_view feature;  // the file's name without .json
    std::string_view text;     // the file's bytes
};

// Every shape file of the current major, sorted by feature id.
[[nodiscard]] std::span<const ContractShape> contract_shapes() noexcept;
// A feature id of cli/contract/v<major>/history.json and the minor it first appears in.
struct ContractSince {
    std::string_view feature;
    int minor;
};
// Every feature id of the history with its first minor, compiled in, in the order the history introduces them.
[[nodiscard]] std::span<const ContractSince> contract_since() noexcept;
// The feature ids this binary serves: the shapes whose command it registers, sorted.
[[nodiscard]] std::vector<std::string> contract_features();

}  // namespace jage::core
