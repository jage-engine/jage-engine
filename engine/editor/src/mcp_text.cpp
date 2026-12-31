// What a command printed, as an MCP answer carries it (manual 14, "The answer of a cli.* tool").
#include <atomic>
#include <chrono>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/json.hpp"
#include "jage/editor/commands.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/secret.hpp"

namespace jage::editor {
namespace {

using core::json::Value;

constexpr std::size_t kHead = 16384, kTail = 49152;  // of a text over their sum: a failure's reason stands at the end
constexpr std::size_t kLine = 2048;                  // a cut moves to a line's end when one is this near
constexpr std::size_t kKept = 20;                    // whole texts that stay on disk

std::string well_formed(std::string text) {
    if (core::valid_utf8(text)) return text;
    const std::string_view all(text);
    std::string out;
    for (std::size_t i = 0; i < all.size();) {
        std::size_t n = 1;
        while (n <= 4 && !core::valid_utf8(all.substr(i, n))) ++n;
        const bool whole = n <= 4;
        out += whole ? all.substr(i, n) : std::string_view("\xEF\xBF\xBD");
        i += whole ? n : 1;
    }
    return out;
}

// The text whole in a file of this user's alone, the oldest ones over kKept removed; empty when it cannot be kept.
std::string keep(std::string_view command, std::string_view key, std::string_view text) {
    static std::atomic<std::uint32_t> count{0};
    const std::string folder = platform::join(platform::engine_data_directory(), "logs/mcp");
    const platform::EngineRootAccess own_folder(platform::EngineRoot::McpTexts, folder, platform::EngineFolderOnly{});
    if (!platform::create_private_directories(folder)) return {};
    std::vector<platform::FileInfo> held;  // sorted by name, which starts with the time
    if (platform::list_directory(folder, held))
        for (std::size_t i = 0; i + kKept <= held.size(); ++i) (void)platform::remove_file(platform::join(folder, held[i].name));
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const std::string path = platform::join(folder, std::to_string(now) + "-" + std::to_string(platform::current_process_id()) + "-" + std::to_string(count.fetch_add(1)) + "-" +
                                                        std::string(command) + "-" + std::string(key) + ".txt");
    return platform::create_private(path, std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) ? path : std::string();
}

}  // namespace

void add_mcp_text(core::json::Object& value, std::string_view key, std::string_view command, std::string printed, std::span<const std::string> named) {
    if (printed.empty()) return;
    std::string text = platform::without_secrets(well_formed(std::move(printed)), named);
    const std::string name(key);
    if (text.size() <= kHead + kTail) { value.emplace_back(name, Value(std::move(text))); return; }
    std::size_t head = core::utf8_prefix(text, kHead), tail = text.size() - kTail;
    if (const std::size_t end = text.rfind('\n', head - 1); end != std::string::npos && end + kLine >= head) head = end + 1;
    while (tail < text.size() && (static_cast<unsigned char>(text[tail]) & 0xC0u) == 0x80u) ++tail;
    if (const std::size_t end = text.find('\n', tail - 1); end != std::string::npos && end < tail + kLine) tail = end + 1;
    const std::string path = keep(command, key, text);
    const std::string where = path.empty() ? "it could not be kept in a file: run the command in a terminal to read it whole" : "the whole text: " + path;
    std::string shown = text.substr(0, head);
    if (!shown.ends_with('\n')) shown += '\n';
    shown += "[" + std::to_string(tail - head) + " of " + std::to_string(text.size()) + " bytes left out here; " + where + "]\n";
    shown += std::string_view(text).substr(tail);
    value.emplace_back(name, Value(std::move(shown)));
    value.emplace_back(name + "_bytes", Value(static_cast<std::int64_t>(text.size())));
    if (!path.empty()) value.emplace_back(name + "_file", Value(path));
}

}  // namespace jage::editor
