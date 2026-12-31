#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

#include "jage/core/registry.hpp"

namespace jage::core {

// What a code editor does with the file (manual 22, "The files of a code editor").
enum class CodeFileUse : std::uint8_t {
    Schema,       // checks and completes markup that names the schema's namespace
    PlainSchema,  // the same for markup without a namespace
    Catalog,      // leads from the namespace to the schema
    StyleData,    // the properties and states of a stylesheet
};

// A file the engine writes into a project's cache/code for the code editors of its people: the same bytes on every system, no path, no time.
struct CodeFile {
    std::string_view path;  // below cache/code
    CodeFileUse use = CodeFileUse::Schema;
    void (*write)(std::string& out) = nullptr;
    // PlainSchema: whether a file of a project is one it checks; an empty text asks by the name alone.
    bool (*reads)(std::string_view path, std::string_view text) = nullptr;
};

extern Registry<CodeFile> code_file_registry;

[[nodiscard]] std::span<const CodeFile> code_files() noexcept;  // sorted by path

}  // namespace jage::core

#define JAGE_CODE_FILE(path, use, ...) \
    JAGE_REGISTER(::jage::core::code_file_registry, ::jage::core::CodeFile{path, use, __VA_ARGS__})
