#pragma once
// The shape of a GLSL ES text after a driver inlines every call: its function table folded from an entry (manual 07, "GLSL ES").
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace jage::shaders::test {

struct GlslShape {
    std::uint64_t lines = 0;           // statement lines, every call counted as one inlined copy of its callee, loops once
    std::uint64_t texture_reads = 0;   // texture* (not textureSize) and texelFetch* calls
    std::uint64_t ladder_copies = 0;   // copies of a slot ladder: a switch on slot_of
    std::uint64_t record_choices = 0;  // copies of a record read's choice of record texture: a conditional on JageRecordMap
    std::string error;                 // a text the fold does not understand: no entry, an unknown callee or a recursion
};

namespace detail {

inline bool identifier_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

// The arguments of a parameter list or a call from its opening parenthesis: their count, or of the parameters, 0 for "" and "void".
inline std::size_t argument_count(std::string_view s, std::size_t open) {
    int depth = 0;
    std::size_t commas = 0;
    bool any = false;
    std::size_t at = open;
    for (; at < s.size(); ++at) {
        const char c = s[at];
        if (c == '(' || c == '[') ++depth;
        else if (c == ')' || c == ']') { if (--depth == 0) break; }
        else if (c == ',' && depth == 1) ++commas;
        else if (depth >= 1 && c != ' ') any = true;
    }
    const std::string_view inside = s.substr(open + 1, at > open ? at - open - 1 : 0);
    if (!any || inside == "void") return 0;
    return commas + 1;
}

struct Function { std::vector<std::string_view> body; };
using Key = std::pair<std::string, std::size_t>;  // name and argument count: SPIRV-Cross overloads differ in them or in types only

struct Folder {
    std::map<Key, Function> functions;
    std::map<std::string, bool, std::less<>> names;
    std::map<Key, GlslShape> done;
    std::map<Key, bool> open;
    std::string error;

    GlslShape fold(const Key& key) {
        if (const auto it = done.find(key); it != done.end()) return it->second;
        if (open[key]) { error = "the call graph recurses through " + key.first; return {}; }
        open[key] = true;
        GlslShape own;
        for (const std::string_view line : functions.at(key).body) {
            const std::size_t first = line.find_first_not_of(' ');
            if (first == std::string_view::npos || line.substr(first) == "{" || line.substr(first) == "}") continue;
            ++own.lines;
            if (line.find("switch (slot_of(") != std::string_view::npos) ++own.ladder_copies;
            if (line.find("if (") != std::string_view::npos && line.find("JageRecordMap_v.") != std::string_view::npos) ++own.record_choices;
            for (std::size_t at = 0; at < line.size(); ++at) {
                if (line[at] != '(' || at == 0 || !identifier_char(line[at - 1])) continue;
                std::size_t begin = at;
                while (begin > 0 && identifier_char(line[begin - 1])) --begin;
                const std::string_view name = line.substr(begin, at - begin);
                if ((name.starts_with("texture") && !name.starts_with("textureSize") && !name.starts_with("textureQuery")) || name.starts_with("texelFetch")) ++own.texture_reads;
                if (!names.contains(name)) continue;
                const Key callee{std::string(name), argument_count(line, at)};
                if (!functions.contains(callee)) { error = "the call " + callee.first + " with " + std::to_string(callee.second) + " arguments names no function of the text"; continue; }
                const GlslShape f = fold(callee);
                own.lines += f.lines;
                own.texture_reads += f.texture_reads;
                own.ladder_copies += f.ladder_copies;
                own.record_choices += f.record_choices;
            }
        }
        open[key] = false;
        done.emplace(key, own);
        return own;
    }
};

// SPIRV-Cross's layout: a function is a line "<type> <name>(<parameters>)" at column 0, "{" on the next line, its body up to "}" at column 0.
inline void read_functions(std::string_view text, Folder& folder) {
    std::vector<std::string_view> lines;
    for (std::size_t b = 0; b < text.size();) {
        const std::size_t e = text.find('\n', b);
        lines.push_back(text.substr(b, e == std::string_view::npos ? std::string_view::npos : e - b));
        if (e == std::string_view::npos) break;
        b = e + 1;
    }
    for (std::size_t i = 0; i + 1 < lines.size(); ++i) {
        const std::string_view h = lines[i];
        if (h.empty() || !detail::identifier_char(h[0]) || h.back() != ')' || lines[i + 1] != "{") continue;
        const std::size_t open = h.find('(');
        if (open == std::string_view::npos || open == 0 || !detail::identifier_char(h[open - 1])) continue;
        std::size_t begin = open;
        while (begin > 0 && detail::identifier_char(h[begin - 1])) --begin;
        if (begin == 0) continue;
        detail::Function f;
        std::size_t j = i + 2;
        for (; j < lines.size() && lines[j] != "}"; ++j) f.body.push_back(lines[j]);
        const std::string name(h.substr(begin, open - begin));
        folder.names[name] = true;
        folder.functions.try_emplace(detail::Key{name, detail::argument_count(h, open)}, std::move(f));
        i = j;
    }
}

// The calls of a function's body to functions of the text, by the fold's rule.
template <typename Visit>
void each_call(Folder& folder, const Key& key, Visit&& visit) {
    for (const std::string_view line : folder.functions.at(key).body) {
        for (std::size_t at = 0; at < line.size(); ++at) {
            if (line[at] != '(' || at == 0 || !identifier_char(line[at - 1])) continue;
            std::size_t begin = at;
            while (begin > 0 && identifier_char(line[begin - 1])) --begin;
            const std::string_view name = line.substr(begin, at - begin);
            if (!folder.names.contains(name)) continue;
            const Key callee{std::string(name), argument_count(line, at)};
            if (folder.functions.contains(callee)) visit(callee);
        }
    }
}

// Whether a fold key is the function `function` (or SPIRV-Cross's `function_<digits>` twin) with `arguments` arguments.
inline bool names_function(const Key& key, std::string_view function, std::size_t arguments) {
    if (key.second != arguments || !key.first.starts_with(function)) return false;
    const std::string_view rest = std::string_view(key.first).substr(function.size());
    if (rest.empty()) return true;
    if (rest.size() < 2 || rest[0] != '_') return false;
    for (const char c : rest.substr(1))
        if (c < '0' || c > '9') return false;
    return true;
}

inline std::uint64_t copies_below(Folder& folder, const Key& key, std::string_view function, std::size_t arguments, std::map<Key, std::uint64_t>& done) {
    if (const auto it = done.find(key); it != done.end()) return it->second;
    if (folder.open[key]) return 0;
    folder.open[key] = true;
    std::uint64_t n = 0;
    each_call(folder, key, [&](const Key& callee) { n += (names_function(callee, function, arguments) ? 1u : 0u) + copies_below(folder, callee, function, arguments, done); });
    folder.open[key] = false;
    done.emplace(key, n);
    return n;
}

}  // namespace detail

inline GlslShape glsl_shape(std::string_view text, std::string_view entry = "main") {
    detail::Folder folder;
    detail::read_functions(text, folder);
    const detail::Key key{std::string(entry), 0};
    if (!folder.functions.contains(key)) return GlslShape{.error = "the text has no function " + std::string(entry) + "()"};
    GlslShape out = folder.fold(key);
    out.error = folder.error;
    return out;
}

// The inlined copies, in the fold from `entry`, of the function `function` (or a `function_<digits>` twin) with `arguments` arguments.
inline std::uint64_t glsl_copies(std::string_view text, std::string_view function, std::size_t arguments, std::string_view entry = "main") {
    detail::Folder folder;
    detail::read_functions(text, folder);
    const detail::Key key{std::string(entry), 0};
    if (!folder.functions.contains(key)) return 0;
    std::map<detail::Key, std::uint64_t> done;
    return detail::copies_below(folder, key, function, arguments, done);
}

}  // namespace jage::shaders::test
