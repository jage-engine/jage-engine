#include "detail.hpp"

#include <charconv>

namespace jage::roads {
bool has_errors(const Problems& problems) noexcept { return detail::failed(problems, 0); }

namespace detail {

bool identifier(Text s) {
    const auto letter = [](char c) { return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z'); };
    return !s.empty() && s.size() <= 64 && letter(s.front()) && std::all_of(s.begin(), s.end(),
        [&](char c) { return letter(c) || (c >= '0' && c <= '9'); });
}

bool kind_name(Text s) {
    return !s.empty() && s.size() <= 64 && std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_';
    });
}

bool coordinate(const Value& v) {
    return array(v) && v.as_array().size() == 2 && number(v.as_array()[0]) && number(v.as_array()[1]);
}

std::string decimal(double value) {
    char buf[64];
    if (std::abs(value) < 0.0005) value = 0;
    const auto result = std::to_chars(buf, buf + sizeof buf, value, std::chars_format::fixed, 3);
    return result.ec == std::errc{} ? std::string(buf, result.ptr) : shortest_number(value);
}

void Fields::bad(Text key, Text allowed, Level level) const {
    const auto* field = v.find(key);
    std::string value = field ? write_line(*field) : "missing";
    if (value.ends_with('\n')) value.pop_back();
    if (value.size() > 120) value = value.substr(0, 117) + "...";
    const std::string path = prefix + std::string(key);
    problems.push_back({id, path, id + "." + path + " is " + value + ", expected " + std::string(allowed) + ".", level});
}

void Fields::choice(Text key, Names choices, bool required) const {
    if ((!required && !v.find(key)) || one(str(v, key), choices)) return;
    std::string options;
    for (Text s : choices) {
        if (!options.empty()) options += " or ";
        options += s;
    }
    bad(key, options);
}

void Fields::range(Text key, double lo, double hi, bool required) const {
    const auto* field = v.find(key);
    if ((field && !number(*field, lo, hi)) || (!field && required))
        bad(key, "a number from " + shortest_number(lo) + " to " + shortest_number(hi));
}

void Fields::unknown(Names names, Object* extra) const {
    if (!object(v)) return;
    for (const auto& pair : v.as_object()) {
        if (one(pair.first, names)) continue;
        if (!(extra && id == "file" && pair.first == "survey"))
            bad(pair.first, "a known field (unknown value kept)", Level::warning);
        if (extra) extra->push_back(pair);
    }
}

bool parse_file(Text text, Text format, Value& root, Problems& problems) {
    const auto fail = [&](Text field, std::string why) {
        problems.push_back({"file", std::string(field), "file." + std::string(field) + " " + why + "."});
        return false;
    };
    if (text.size() > max_bytes) return fail("size", "exceeds 8388608 bytes");
    std::size_t depth = 0, tokens = 0;
    bool quoted = false, escape = false;
    for (char c : text) {
        if (escape) { escape = false; continue; }
        if (quoted && c == '\\') { escape = true; continue; }
        if (c == '"') quoted = !quoted;
        if (quoted) continue;
        if (c == '[' || c == '{') {
            if (++depth > 32) return fail("depth", "exceeds 32 levels");
            ++tokens;
        }
        if ((c == ']' || c == '}') && depth) --depth;
        if (c == ',' || c == ':') ++tokens;
        if (tokens > 600000) return fail("count", "exceeds 600000 structural tokens");
    }
    ParseError error;
    if (!parse(text, root, error)) return fail("json", "at line " + std::to_string(error.line) + " needs valid JSON with finite numbers");
    if (!object(root)) return fail("json", "needs an object");
    const Fields file{root, "file", problems};
    if (str(root, "format") != format) { file.bad("format", format); return false; }
    if (!number(get(root, "version"), 1, 1)) { file.bad("version", "version 1"); return false; }
    std::vector<const Value*> pending{&root};
    while (!pending.empty()) {
        const auto& v = *pending.back();
        pending.pop_back();
        if (array(v)) {
            if (v.as_array().size() > 65536) return fail("count", "exceeds 65536 entries in a list");
            for (const auto& x : v.as_array()) if (object(x) || array(x)) pending.push_back(&x);
        } else if (object(v)) {
            if (v.as_object().size() > 256) return fail("count", "exceeds 256 fields in an object");
            for (const auto& [key, x] : v.as_object()) {
                if (key.size() > 128) return fail("key", "exceeds 128 bytes");
                if (&x != v.find(key)) return fail("key", "repeats " + key);
                if (object(x) || array(x)) pending.push_back(&x);
            }
        }
    }
    return true;
}
}  // namespace detail
}  // namespace jage::roads
