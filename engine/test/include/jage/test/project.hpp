#pragma once
#include <string>
#include <string_view>

namespace jage::test {

// True for an entry a project copy leaves out: cache/, builds/, bin/, obj/ or a file one running process owns (manual 01, "Test layouts").
[[nodiscard]] bool project_copy_skips(std::string_view name, bool directory) noexcept;

// The one way a test copies a project: `from` into `to` without the entries above; false when an entry did not copy, `error` names it.
[[nodiscard]] bool copy_project(std::string_view from, std::string_view to, std::string& error);

}  // namespace jage::test
