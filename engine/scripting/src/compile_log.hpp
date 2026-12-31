#pragma once
#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jage::scripting::detail {

// The warnings of the engine's analysers in a compile's output, each once: the summary repeats them, and MSBuild names the project file in brackets after each.
[[nodiscard]] inline std::vector<std::string> analyzer_lines(std::string_view log) {
    std::vector<std::string> lines;
    for (std::size_t at = 0; at < log.size();) {
        const std::size_t end = std::min(log.find('\n', at), log.size());
        std::string line(log.substr(at, end - at));
        at = end + 1;
        if (line.find(": warning JAGE") == std::string::npos) continue;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (const std::size_t project = line.rfind(" ["); project != std::string::npos && line.back() == ']') line.resize(project);
        if (std::find(lines.begin(), lines.end(), line) == lines.end()) lines.push_back(std::move(line));
    }
    return lines;
}

}  // namespace jage::scripting::detail
