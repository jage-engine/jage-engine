#include "jage/scripting/component_sources.hpp"

#include <algorithm>
#include <charconv>
#include <map>
#include <set>

#include "jage/assets/packages.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"

namespace jage::scripting {
namespace {
namespace platform = jage::platform;

constexpr const char* kFile = "cache/code/components.txt";

// 'w' a word, 's' a string literal's content, else the punctuation itself
struct Token {
    char kind = 0;
    std::string_view text;
    int line = 0;
};

bool word_char(char c) noexcept { return c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || static_cast<unsigned char>(c) >= 0x80; }

std::size_t char_end(std::string_view s, std::size_t at) noexcept {
    std::size_t i = at + 1;
    while (i < s.size() && s[i] != '\'' && s[i] != '\n') i += s[i] == '\\' ? 2 : 1;
    return std::min(i + 1, s.size());
}

// Where a string literal starts at `at`: its opening quote, and whether $ and @ stand before it; false when none starts there.
bool string_start(std::string_view s, std::size_t at, std::size_t& quote, bool& interpolated, bool& verbatim) noexcept {
    quote = at;
    interpolated = verbatim = false;
    while (quote < s.size() && (s[quote] == '$' || s[quote] == '@')) (s[quote++] == '$' ? interpolated : verbatim) = true;
    return quote < s.size() && s[quote] == '"';
}

// The index behind the literal; an interpolated one's holes may hold literals of their own.
std::size_t string_end(std::string_view s, std::size_t quote, bool interpolated, bool verbatim, int depth) noexcept {
    std::size_t run = quote;
    while (run < s.size() && s[run] == '"') ++run;
    if (const std::size_t quotes = run - quote; !verbatim && quotes >= 3) {  // a raw string ends at as many quotes again
        for (std::size_t i = run; i < s.size();) {
            if (s[i] != '"') { ++i; continue; }
            std::size_t end = i;
            while (end < s.size() && s[end] == '"') ++end;
            if (end - i >= quotes) return end;
            i = end;
        }
        return s.size();
    }
    for (std::size_t i = quote + 1; i < s.size();) {
        const char c = s[i];
        if (c == '"') {
            if (!verbatim || i + 1 >= s.size() || s[i + 1] != '"') return i + 1;
            i += 2;
        } else if (!verbatim && c == '\\') {
            i += 2;
        } else if (!verbatim && c == '\n') {
            return i;
        } else if (interpolated && c == '{' && i + 1 < s.size() && s[i + 1] == '{') {
            i += 2;
        } else if (interpolated && c == '{') {
            int open = 1;
            for (++i; i < s.size() && open > 0;) {
                std::size_t inner = 0;
                bool inner_interpolated = false, inner_verbatim = false;
                if (depth < 16 && string_start(s, i, inner, inner_interpolated, inner_verbatim)) i = string_end(s, inner, inner_interpolated, inner_verbatim, depth + 1);
                else if (s[i] == '\'') i = char_end(s, i);
                else { open += s[i] == '{' ? 1 : s[i] == '}' ? -1 : 0; ++i; }
            }
        } else {
            ++i;
        }
    }
    return s.size();
}

std::vector<Token> tokens_of(std::string_view s) {
    std::vector<Token> out;
    int line = 1;
    bool fresh = true;  // only blanks since the line began: a # there is a directive
    const auto skip_to = [&](std::size_t& i, std::size_t end) {
        end = std::min(end, s.size());
        line += static_cast<int>(std::count(s.begin() + static_cast<std::ptrdiff_t>(i), s.begin() + static_cast<std::ptrdiff_t>(end), '\n'));
        i = end;
    };
    for (std::size_t i = 0; i < s.size();) {
        const char c = s[i];
        if (c == '\n') { ++line; fresh = true; ++i; continue; }
        if (c == ' ' || c == '\t' || c == '\r') { ++i; continue; }
        const std::string_view rest = s.substr(i);
        if ((fresh && c == '#') || rest.starts_with("//")) { i = std::min(s.find('\n', i), s.size()); continue; }
        fresh = false;
        if (rest.starts_with("/*")) { const std::size_t end = s.find("*/", i + 2); skip_to(i, end == std::string_view::npos ? s.size() : end + 2); continue; }
        std::size_t quote = 0;
        bool interpolated = false, verbatim = false;
        if (string_start(s, i, quote, interpolated, verbatim)) {
            const std::size_t end = string_end(s, quote, interpolated, verbatim, 0);
            const int at = line;
            const std::string_view text = end > quote + 1 && !interpolated ? s.substr(quote + 1, end - quote - 2) : std::string_view();
            skip_to(i, end);
            out.push_back({'s', text, at});
            continue;
        }
        if (c == '\'') { skip_to(i, char_end(s, i)); continue; }
        if (word_char(c)) {
            std::size_t end = i;
            while (end < s.size() && word_char(s[end])) ++end;
            out.push_back({'w', s.substr(i, end - i), line});
            i = end;
            continue;
        }
        if (c != '@') out.push_back({c, s.substr(i, 1), line});
        ++i;
    }
    return out;
}

// The name in a component attribute's arguments [first, close): false when it is no literal; empty: the struct's own.
bool given_name(const std::vector<Token>& t, std::size_t first, std::size_t close, std::string& name) {
    name.clear();
    std::size_t at = first;
    const auto named = [&](std::size_t i, char sign) { return i + 1 < close && t[i].kind == 'w' && t[i + 1].kind == sign; };
    for (std::size_t i = first; i < close; ++i) if (named(i, ':') && t[i].text == "name") { at = i + 2; break; }
    if (at >= close || named(at, ':') || named(at, '=')) return true;  // the version or a property alone
    std::size_t end = at;
    for (int depth = 0; end < close && (depth > 0 || t[end].kind != ','); ++end) depth += t[end].kind == '(' ? 1 : t[end].kind == ')' ? -1 : 0;
    if (end == at + 1 && t[at].kind == 's') name = t[at].text;
    else if (end == at + 1 && t[at].text == "null") return true;
    else if (end > at + 3 && t[at].text == "nameof" && t[end - 2].kind == 'w') name = t[end - 2].text;
    return !name.empty() && name.find('\\') == std::string::npos;
}
}  // namespace

std::vector<ComponentSource> declared_components(std::string_view source) {
    std::vector<ComponentSource> out;
    const std::vector<Token> t = tokens_of(source);
    bool pending = false;  // a component attribute waits for its struct
    std::string name;
    for (std::size_t i = 0; i < t.size(); ++i) {
        if (t[i].kind == '[') {
            std::size_t k = i + 1;
            while (k < t.size() && t[k].kind != ']') {
                std::string_view attribute;
                for (; k < t.size() && (t[k].kind == 'w' || t[k].kind == '.' || t[k].kind == ':'); ++k) if (t[k].kind == 'w') attribute = t[k].text;
                if (attribute.ends_with("Attribute")) attribute.remove_suffix(std::string_view("Attribute").size());
                const bool component = attribute == "Component" || attribute == "SharedComponent";
                std::size_t first = k, close = k;
                if (k < t.size() && t[k].kind == '(') {
                    first = close = k + 1;
                    for (int depth = 1; close < t.size(); ++close) if ((depth += t[close].kind == '(' ? 1 : t[close].kind == ')' ? -1 : 0) == 0) break;
                    k = std::min(close + 1, t.size());
                }
                if (component) pending = given_name(t, first, close, name);
                while (k < t.size() && t[k].kind != ',' && t[k].kind != ']') ++k;
                if (k < t.size() && t[k].kind == ',') ++k;
            }
            i = k;
            continue;
        }
        if (!pending) continue;
        static constexpr std::string_view kBefore[] = {"public", "internal", "private", "protected", "file", "new", "readonly", "ref", "unsafe", "partial", "record"};
        if (t[i].text == "struct" && i + 1 < t.size() && t[i + 1].kind == 'w') out.push_back({name.empty() ? std::string(t[i + 1].text) : name, {}, t[i + 1].line});
        else if (t[i].kind == 'w' && std::ranges::find(kBefore, t[i].text) != std::end(kBefore)) continue;
        pending = false;
    }
    return out;
}

std::vector<ComponentSource> component_sources(std::string_view project) {
    JAGE_PROFILE_ZONE("script.component_sources", "scripting");
    std::vector<ComponentSource> out;
    std::string text;
    if (!platform::read_text(platform::join(project, kFile), text)) return out;
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        const std::string_view row = std::string_view(text).substr(at, end - at);
        at = end + 1;
        const std::size_t a = row.find('\t'), b = a == std::string_view::npos ? a : row.find('\t', a + 1);
        ComponentSource s;
        if (b == std::string_view::npos || std::from_chars(row.data() + b + 1, row.data() + row.size(), s.line).ec != std::errc()) continue;
        s.type = row.substr(0, a);
        s.file = row.substr(a + 1, b - a - 1);
        out.push_back(std::move(s));
    }
    return out;
}

bool write_component_sources(const std::string& project, const std::string& lists_dir, std::string& error) {
    const std::string root = platform::normalize(project) + "/";
    std::vector<std::string> outside = {"cache/"};  // the generators' files and the packages of a feed or git
    std::vector<jage::assets::GamePackage> packages;
    if (!jage::assets::read_packages(project, packages, error)) return false;
    for (const jage::assets::GamePackage& package : packages) {
        const std::string folder = platform::normalize(platform::is_absolute(package.folder) ? package.folder : platform::join(project, package.folder)) + "/";
        if (folder.starts_with(root) && folder.size() > root.size()) outside.push_back(folder.substr(root.size()));
    }
    std::vector<platform::FileInfo> lists;
    if (!platform::list_directory(lists_dir, lists)) { error = "cannot read " + lists_dir; return false; }
    std::set<std::string> files;
    std::string text;
    for (const platform::FileInfo& list : lists) {
        if (list.directory || !list.name.ends_with(".inputs") || !platform::read_text(platform::join(lists_dir, list.name), text)) continue;
        for (std::size_t at = 0; at < text.size();) {
            const std::size_t end = std::min(text.find('\n', at), text.size());
            std::string_view row = std::string_view(text).substr(at, end - at);
            at = end + 1;
            if (!row.starts_with("compile ")) continue;
            row.remove_prefix(8);
            row = row.substr(0, row.find('|'));
            if (row.ends_with('\r')) row.remove_suffix(1);
            const std::string path = platform::normalize(std::string(row));
            if (!path.starts_with(root)) continue;
            const std::string file = path.substr(root.size());
            if (std::ranges::none_of(outside, [&](const std::string& folder) { return file.starts_with(folder); })) files.insert(file);
        }
    }
    std::map<std::string, ComponentSource> found;
    for (const std::string& file : files) {
        if (!platform::read_text(root + file, text)) continue;
        for (ComponentSource& s : declared_components(text)) {
            s.file = file;
            const std::string type = s.type;
            (void)found.emplace(type, std::move(s));
        }
    }
    std::string rows, before;
    for (const auto& [type, s] : found) rows += type + "\t" + s.file + "\t" + std::to_string(s.line) + "\n";
    const std::string target = platform::join(project, kFile);
    if (platform::read_text(target, before) && before == rows) return true;
    if (platform::write_text(target, rows)) return true;
    error = "cannot write " + target;
    return false;
}

}  // namespace jage::scripting
