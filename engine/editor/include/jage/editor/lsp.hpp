#pragma once
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/platform/process.hpp"

// Language server bridge: a minimal LSP client over stdio for clangd and the .NET language server.
namespace jage::editor {

struct LspDiagnostic { std::string file; int line = 1, column = 1; int severity = 1; std::string message; };

class LanguageServer {
public:
    ~LanguageServer();
    // program: "clangd" or the C# server command; root: the project folder
    [[nodiscard]] bool start(std::string_view program, std::span<const std::string_view> args, std::string_view root, std::string& error);
    void stop();
    [[nodiscard]] bool running() const noexcept { return process_ != nullptr && process_->running(); }
    void open_document(std::string_view file);
    void change_document(std::string_view file, std::string_view text);
    // Reads pending messages; true when diagnostics changed.
    [[nodiscard]] bool poll();
    [[nodiscard]] std::vector<LspDiagnostic> diagnostics(std::string_view file) const;
    [[nodiscard]] const std::map<std::string, std::vector<LspDiagnostic>>& all_diagnostics() const noexcept JAGE_LIFETIMEBOUND { return diagnostics_; }
    [[nodiscard]] bool hover(std::string_view file, int line, int column, std::string& out, int timeout_ms = 2000);
    [[nodiscard]] bool initialized() const noexcept { return initialized_; }
    // framing helpers (tests)
    [[nodiscard]] static std::string frame(std::string_view json);
    [[nodiscard]] static bool unframe(std::string& buffer, std::string& json);

private:
    void send(const core::json::Value& message);
    bool handle(const core::json::Value& message);
    std::unique_ptr<platform::Process> process_;
    std::string buffer_, root_;
    std::map<std::string, std::vector<LspDiagnostic>> diagnostics_;
    std::map<std::string, int> versions_;
    std::map<std::int64_t, core::json::Value> responses_;
    std::int64_t next_id_ = 1;
    bool initialized_ = false;
};

[[nodiscard]] std::string file_uri(std::string_view path);
[[nodiscard]] std::string path_from_uri(std::string_view uri);

}  // namespace jage::editor
