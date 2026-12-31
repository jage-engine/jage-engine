#include "jage/core/code_files.hpp"

namespace jage::core {

constinit Registry<CodeFile> code_file_registry{"code files", "core", [](const CodeFile& f) noexcept { return f.path; }};

std::span<const CodeFile> code_files() noexcept { return code_file_registry.all(); }

}  // namespace jage::core
