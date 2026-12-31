#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// Writes the Python surface of this build (binding source, stubs, reference) from its registries; deterministic.
namespace jage::python {

struct GeneratorOutput {
    std::string includes;    // #include lines the bindings need (each on its own line)
    std::string bindings;    // statements inside `register_extensions(nb::module_& m)`, nanobind as `nb` in scope
    std::vector<std::pair<std::string, std::string>> stubs;  // (submodule, stub text): "editor" -> _jage/editor.pyi
    std::vector<std::string> package_exports;  // names of root bindings to re-export from jage
    std::string reference;   // Markdown appended to python.md
};

struct GeneratorExtension {
    std::string_view name;
    void (*generate)(GeneratorOutput& out);
};
struct GeneratorExtensionRegistration { explicit GeneratorExtensionRegistration(const GeneratorExtension& e) noexcept; };
[[nodiscard]] std::span<const GeneratorExtension> generator_extensions() noexcept;  // sorted by name

// The most translation units the bindings split into besides jage_generated.cpp (`jage python --units`).
inline constexpr std::uint32_t kMaxBindingUnits = 64;
// The most text one compile of the bindings may hold, including its common and unit headers (manual 20).
inline constexpr std::size_t kMaxBindingUnitText = 256 * 1024;  // a jage_generated_types_NN.cpp
inline constexpr std::size_t kMaxBindingMainText = 512 * 1024;  // jage_generated.cpp: enums, extensions; a jage_generated_cli_NN.cpp
inline constexpr std::uint32_t kBindingCliFiles = 8;            // the files the command functions may fill, `_cli_files` of the module's CMakeLists.txt
// The generated files: (relative path, text), sorted by path; each type unit has its own source and dependency header.
[[nodiscard]] std::vector<std::pair<std::string, std::string>> generate_files(std::uint32_t units = 1, std::size_t max_cli = kMaxBindingMainText);
// Empty when every compile of `files` is within the bounds, else the message naming the file, its size, the bound and --units.
[[nodiscard]] std::string binding_size_error(const std::vector<std::pair<std::string, std::string>>& files, std::uint32_t units, std::size_t max_unit = kMaxBindingUnitText,
                                             std::size_t max_main = kMaxBindingMainText);
void generate_reference(std::string& out);  // python.md

[[nodiscard]] std::string python_identifier(std::string_view name);
// python_identifier, plus a trailing underscore for names jage.cli defines itself (`jage run` is jage.cli.run_)
[[nodiscard]] std::string cli_identifier(std::string_view command);
[[nodiscard]] std::string cpp_literal(std::string_view text);
[[nodiscard]] std::string python_literal(std::string_view text);

}  // namespace jage::python

#define JAGE_PYTHON_GEN_CONCAT2(a, b) a##b
#define JAGE_PYTHON_GEN_CONCAT(a, b) JAGE_PYTHON_GEN_CONCAT2(a, b)
#define JAGE_PYTHON_GENERATOR_EXTENSION(name, fn)                                                                \
    static const ::jage::python::GeneratorExtensionRegistration JAGE_PYTHON_GEN_CONCAT(jage_pygen_, __LINE__){ \
        ::jage::python::GeneratorExtension{name, fn}}
