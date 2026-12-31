#pragma once
// The words of the command line CreateProcessW takes, in UTF-8 (manual 04, "process.hpp").

#include <algorithm>
#include <string>
#include <string_view>

namespace jage::platform::detail {

// Quotes one argument the way CommandLineToArgvW parses it.
[[nodiscard]] inline std::string quoted_argument(std::string_view a) {
    if (!a.empty() && a.find_first_of(" \t\"") == std::string_view::npos) return std::string(a);
    std::string out = "\"";
    std::size_t backslashes = 0;
    for (const char c : a) {
        if (c == '\\') { ++backslashes; continue; }
        out.append(c == '"' ? backslashes * 2 + 1 : backslashes, '\\');
        backslashes = 0;
        out += c;
    }
    out.append(backslashes * 2, '\\');
    out += '"';
    return out;
}

// The program goes with backslashes: cmd.exe reads the /c of C:/Windows/cmd.exe as its option.
[[nodiscard]] inline std::string quoted_program(std::string_view program) {
    std::string path(program);
    std::replace(path.begin(), path.end(), '/', '\\');
    return quoted_argument(path);
}

}  // namespace jage::platform::detail
