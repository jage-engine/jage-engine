#pragma once
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/registry.hpp"
#include "jage/ui/style.hpp"

// The mistakes in a project's markup and stylesheets with their places (`jage ui check`, manual 13 "Checking screens").
namespace jage::ui {

// A stylesheet or a table of terms an engine part ships; a project's screens may name what is in it.
struct EngineWords {
    std::string_view name;
    enum class Kind : std::uint8_t { Sheet, Terms } kind = Kind::Sheet;
    std::string_view (*text)() = nullptr;
};
extern core::Registry<EngineWords> engine_words_registry;

struct UiFinding {
    std::string file;  // relative to UiCheck::root, `/` between folders
    TextPlace place;
    bool warning = false;  // the project's code names the word, so it can be right
    IssueKind kind = IssueKind::Syntax;
    std::string message;
};
struct UiCheck {
    std::string root;  // the project's folder, else the folder checked
    std::size_t files = 0;
    std::vector<UiFinding> findings;  // sorted by file and place
    [[nodiscard]] std::size_t errors() const noexcept;
};
// `path` is a project, a folder or one file; a markup file brings the stylesheets it names. False when it cannot be read, with the reason.
[[nodiscard]] bool check_ui(std::string_view path, UiCheck& out, std::string& error);
[[nodiscard]] core::json::Value ui_check_json(const UiCheck& check);

// The names a source file (C# or C++) holds as text: whole literals, and the beginning of those that go on with a value.
struct CodeWord { std::string text; int line = 1; bool begins = false; };
[[nodiscard]] std::vector<CodeWord> code_words(std::string_view source);

}  // namespace jage::ui

#define JAGE_ENGINE_WORDS(name, kind, fn) \
    JAGE_REGISTER(::jage::ui::engine_words_registry, ::jage::ui::EngineWords{name, ::jage::ui::EngineWords::Kind::kind, fn})
