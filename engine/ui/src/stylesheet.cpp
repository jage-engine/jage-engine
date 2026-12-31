#include "jage/ui/stylesheet.hpp"

#include <algorithm>
#include <cstdlib>

#include "jage/core/json.hpp"
#include "jage/platform/adapter.hpp"

namespace jage::ui {
namespace {
std::string_view trim(std::string_view s) { while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) s.remove_prefix(1); while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1); return s; }
bool is_ident(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80; }
bool parse_pseudo(std::string_view p, std::uint8_t& bits) {
    if (p == "hover") bits |= static_cast<std::uint8_t>(Pseudo::Hover); else if (p == "active") bits |= static_cast<std::uint8_t>(Pseudo::Active); else if (p == "focus") bits |= static_cast<std::uint8_t>(Pseudo::Focus);
    else if (p == "disabled") bits |= static_cast<std::uint8_t>(Pseudo::Disabled); else if (p == "checked") bits |= static_cast<std::uint8_t>(Pseudo::Checked); else if (p == "root") bits |= static_cast<std::uint8_t>(Pseudo::Root);
    else if (p == "enabled") bits |= static_cast<std::uint8_t>(Pseudo::Enabled); else if (p == "selected") bits |= static_cast<std::uint8_t>(Pseudo::Selected); else return false;
    return true;
}
// `open_line`: the line of a comment without its end, which takes the rest of the text; 0 when every one ends
std::string strip_comments(std::string_view s, int& open_line) {
    std::string out;
    out.reserve(s.size());
    open_line = 0;
    for (std::size_t i = 0; i < s.size();) {
        if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '*') { const std::size_t end = s.find("*/", i + 2); if (end == std::string_view::npos) { open_line = 1 + static_cast<int>(std::count(out.begin(), out.end(), '\n')); break; } for (std::size_t k = i; k < end + 2; ++k) if (s[k] == '\n') out.push_back('\n'); i = end + 2; continue; }
        out.push_back(s[i++]);
    }
    return out;
}
}  // namespace

std::uint32_t Selector::specificity() const noexcept {
    std::uint32_t ids = 0, classes = 0, types = 0;
    for (const SimpleSelector& p : parts) {
        if (!p.name.empty()) ++ids;
        classes += static_cast<std::uint32_t>(p.classes.size());
        for (int b = 0; b < 8; ++b) if (p.pseudo & (1u << b)) ++classes;
        if (!p.type.empty() && p.type != "*") ++types;
    }
    return (ids << 16) | (classes << 8) | types;
}

std::string Selector::text() const {
    std::string s;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) s += child_combinator[i - 1] ? " > " : " ";
        const SimpleSelector& p = parts[i];
        s += p.type;
        if (!p.name.empty()) s += "#" + p.name;
        for (const std::string& c : p.classes) s += "." + c;
        static constexpr const char* names[] = {"hover", "active", "focus", "disabled", "checked", "root", "enabled", "selected"};
        for (int b = 0; b < 8; ++b) if (p.pseudo & (1u << b)) s += std::string(":") + names[b];
        if (p.type.empty() && p.name.empty() && p.classes.empty() && p.pseudo == 0) s += "*";
    }
    return s;
}

bool parse_selector(std::string_view text, Selector& out, std::string& error) {
    out = Selector{};
    text = trim(text);
    if (text.empty()) { error = "empty selector"; return false; }
    std::size_t i = 0;
    bool pending_child = false;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        if (i < text.size() && text[i] == '>') { pending_child = true; ++i; continue; }
        if (i >= text.size()) break;
        SimpleSelector part;
        bool any = false;
        while (i < text.size() && text[i] != ' ' && text[i] != '\t' && text[i] != '>') {
            const char c = text[i];
            if (c == '*') { part.type.clear(); ++i; any = true; continue; }
            if (c == '#' || c == '.' || c == ':') {
                ++i;
                const std::size_t start = i;
                while (i < text.size() && is_ident(text[i])) ++i;
                const std::string_view ident = text.substr(start, i - start);
                if (ident.empty()) { error = "selector: empty identifier after '" + std::string(1, c) + "'"; return false; }
                if (c == '#') part.name = std::string(ident);
                else if (c == '.') part.classes.emplace_back(ident);
                else if (!parse_pseudo(ident, part.pseudo)) { error = "selector: unknown pseudo-class :" + std::string(ident); return false; }
                any = true;
                continue;
            }
            if (is_ident(c)) { const std::size_t start = i; while (i < text.size() && is_ident(text[i])) ++i; part.type = std::string(text.substr(start, i - start)); any = true; continue; }
            error = "selector: unexpected '" + std::string(1, c) + "'";
            return false;
        }
        if (!any) continue;
        if (!out.parts.empty()) out.child_combinator.push_back(pending_child);
        out.parts.push_back(std::move(part));
        pending_child = false;
    }
    if (out.parts.empty()) { error = "empty selector"; return false; }
    return true;
}

namespace {
// a name in a map with or without a transparent comparator (the stylesheet parser's maps have none)
template <class Map> auto find_name(const Map& m, std::string_view name) {
    if constexpr (requires { typename Map::key_compare::is_transparent; }) return m.find(name);
    else return m.find(std::string(name));
}
// var() from the scope first, then from `variables`, else its fallback: the one body of every substitute_variables
template <class Variables> void substitute_into(std::string_view value, const std::map<std::string, std::string, std::less<>>* scope, const Variables& variables, std::string& out) {
    out.assign(value.data(), value.size());
    for (int guard = 0; guard < 16; ++guard) {
        const std::size_t at = out.find("var(");
        if (at == std::string::npos) break;
        int depth = 0;
        std::size_t end = at + 3;
        for (; end < out.size(); ++end) { if (out[end] == '(') ++depth; else if (out[end] == ')') { if (--depth == 0) break; } }
        if (end >= out.size()) break;
        const std::string_view inner = trim(std::string_view(out).substr(at + 4, end - at - 4));
        const std::size_t comma = inner.find(',');
        const std::string_view name = trim(inner.substr(0, comma));
        const std::string_view fallback = comma == std::string_view::npos ? std::string_view() : trim(inner.substr(comma + 1));
        std::string_view replacement = fallback;
        if (scope != nullptr) {
            if (const auto in_scope = scope->find(name); in_scope != scope->end()) replacement = in_scope->second;
            else if (const auto it = find_name(variables, name); it != variables.end()) replacement = it->second;
        } else if (const auto it = find_name(variables, name); it != variables.end()) {
            replacement = it->second;
        }
        // copy when replacement aliases inside `out` (the fallback slice)
        if (replacement.data() >= out.data() && replacement.data() < out.data() + out.size()) {
            const std::size_t rel = static_cast<std::size_t>(replacement.data() - out.data());
            const std::size_t len = replacement.size();
            if (at == 0 && end + 1 == out.size()) { out.erase(rel + len); out.erase(0, rel); continue; }
            std::string copy(replacement);
            out.replace(at, end - at + 1, copy);
        } else {
            out.replace(at, end - at + 1, replacement);
        }
    }
}
}  // namespace

std::string substitute_variables(std::string_view value, const std::map<std::string, std::string>& variables) { return substitute_variables(value, nullptr, variables); }

std::string substitute_variables(std::string_view value, const std::map<std::string, std::string, std::less<>>* scope, const std::map<std::string, std::string>& variables) {
    std::string out;
    substitute_into(value, scope, variables, out);
    return out;
}

void substitute_variables_into(std::string_view value, const std::map<std::string, std::string, std::less<>>* scope, const std::map<std::string, std::string, std::less<>>& variables, std::string& out) {
    substitute_into(value, scope, variables, out);
}

std::vector<Declaration> parse_declarations(std::string_view text, const std::map<std::string, std::string>& variables, std::vector<StyleIssue>& issues, int line) {
    std::vector<Declaration> out;
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t semi = text.find(';', start);
        if (semi == std::string_view::npos) semi = text.size();
        const std::string_view item = trim(text.substr(start, semi - start));
        start = semi + 1;
        if (item.empty()) continue;
        const std::size_t colon = item.find(':');
        if (colon == std::string_view::npos) { issues.push_back(StyleIssue{line, "declaration without ':' : " + std::string(item)}); continue; }
        Declaration d;
        d.property = std::string(trim(item.substr(0, colon)));
        const std::string_view raw = trim(item.substr(colon + 1));
        d.value = substitute_variables(raw, variables);
        if (raw.find("var(") != std::string_view::npos) d.source = std::string(raw);
        out.push_back(std::move(d));
    }
    return out;
}

bool Stylesheet::parse(std::string_view source_in, std::vector<StyleIssue>& issues, std::string_view name) {
    name_ = std::string(name);
    content_hash_ = core::content_hash(source_in);
    int open_comment = 0;
    const std::string source = strip_comments(source_in, open_comment);
    valid_ = parse_block(source, -1, 1, issues, static_cast<std::uint32_t>(rules_.size()));
    if (open_comment > 0) { issues.push_back(StyleIssue{open_comment, "unterminated comment"}); valid_ = false; }
    return valid_;
}

bool Stylesheet::parse_block(std::string_view source, int media, int line, std::vector<StyleIssue>& issues, std::uint32_t base_order) {
    std::size_t i = 0;
    bool ok = true;
    auto count_lines = [&](std::size_t from, std::size_t to) { for (std::size_t k = from; k < to && k < source.size(); ++k) if (source[k] == '\n') ++line; };
    while (i < source.size()) {
        const std::size_t open = source.find('{', i);
        // a statement without a block (@import, a stray ';' or '}') costs itself alone
        if (const std::size_t end = source.find_first_of(";}", i); end != std::string_view::npos && end < open) {
            const std::string_view statement = trim(source.substr(i, end - i));
            count_lines(i, end);
            std::string message = statement.starts_with("@") ? "at-rules are not supported: " : source[end] == '}' ? "a '}' closes no block" : "text outside a rule: ";
            if (source[end] != '}' || statement.starts_with("@")) message += statement;
            else if (!statement.empty()) message.append(" after ").append(statement);
            issues.push_back(StyleIssue{line, std::move(message)});
            ok = false;
            i = end + 1;
            continue;
        }
        if (open == std::string_view::npos) { if (!trim(source.substr(i)).empty()) { issues.push_back(StyleIssue{line, "text after the last rule"}); ok = false; } break; }
        const std::string_view head = trim(source.substr(i, open - i));
        count_lines(i, open);
        const int rule_line = line;
        int depth = 1;
        std::size_t close = open + 1;
        for (; close < source.size() && depth > 0; ++close) { if (source[close] == '{') ++depth; else if (source[close] == '}') { if (--depth == 0) break; } }
        if (close >= source.size()) { issues.push_back(StyleIssue{rule_line, "unterminated block"}); return false; }
        const std::string_view body = source.substr(open + 1, close - open - 1);
        const int body_line = line;
        count_lines(open, close + 1);
        i = close + 1;
        if (head.starts_with("@media") && (head.size() == 6 || head[6] == ' ' || head[6] == '(' || head[6] == '\t' || head[6] == '\n')) {
            if (media >= 0) { issues.push_back(StyleIssue{rule_line, "@media rules cannot be nested"}); ok = false; continue; }
            MediaCondition condition;
            std::string error;
            if (!parse_media_condition(head.substr(6), condition, error)) { issues.push_back(StyleIssue{rule_line, "@media: " + error}); ok = false; continue; }
            media_.push_back(std::move(condition));
            if (!parse_block(body, static_cast<int>(media_.size()) - 1, body_line, issues, base_order)) ok = false;
            continue;
        }
        if (head.starts_with("@")) { issues.push_back(StyleIssue{rule_line, "at-rules are not supported: " + std::string(head)}); ok = false; continue; }
        // variables: inside :root or any rule, "--name: value"; inside @media they belong to that condition
        Rule rule;
        rule.order = base_order + static_cast<std::uint32_t>(rules_.size());
        rule.media = media;
        rule.line = rule_line;
        std::string decl_text;
        std::size_t s = 0;
        while (s < body.size()) {
            std::size_t semi = body.find(';', s);
            if (semi == std::string_view::npos) semi = body.size();
            const std::string_view item = trim(body.substr(s, semi - s));
            s = semi + 1;
            if (item.starts_with("--")) {
                const std::size_t colon = item.find(':');
                if (colon == std::string_view::npos) continue;
                const std::string key(trim(item.substr(0, colon))), value(trim(item.substr(colon + 1)));
                rule.variables.emplace_back(key, value);
                if (media < 0) { variables_[key] = value; continue; }
                MediaVariables* target = nullptr;
                for (MediaVariables& mv : media_variables_) if (mv.media == media) target = &mv;
                if (target == nullptr) { media_variables_.push_back(MediaVariables{media, {}}); target = &media_variables_.back(); }
                target->values[key] = value;
                continue;
            }
            if (!item.empty()) { decl_text += item; decl_text += ';'; }
        }
        std::size_t sel_start = 0;
        while (sel_start <= head.size()) {
            std::size_t comma = head.find(',', sel_start);
            if (comma == std::string_view::npos) comma = head.size();
            Selector sel;
            std::string error;
            if (parse_selector(head.substr(sel_start, comma - sel_start), sel, error)) rule.selectors.push_back(std::move(sel));
            else { issues.push_back(StyleIssue{rule_line, error}); ok = false; }
            sel_start = comma + 1;
        }
        rule.declarations = parse_declarations(decl_text, variables_, issues, rule_line);
        rule.compiled.reserve(rule.declarations.size());
        for (const Declaration& d : rule.declarations) {
            CompiledDeclaration cd;
            const bool has_var = !d.source.empty();
            const std::string_view raw_text = has_var ? std::string_view(d.source) : std::string_view(d.value);
            std::string note;
            if (compile_declaration(d.property, raw_text, has_var, cd, rule.compiled_strings, rule.compiled_transitions, &note, &rule.compiled_extras)) {
                if (!note.empty()) issues.push_back(StyleIssue{rule_line, std::move(note)});
                rule.compiled.push_back(cd);
                if (cd.property == PropertyId::Transition) rule.last_transition = static_cast<std::uint32_t>(rule.compiled.size());
            } else {
                issues.push_back(StyleIssue{rule_line, "unknown declaration " + d.property + ": " + d.value});
            }
        }
        if (!rule.selectors.empty() && !rule.declarations.empty()) rules_.push_back(std::move(rule));
        else if (!rule.selectors.empty() && !rule.variables.empty()) scopes_.push_back(std::move(rule));  // a variables-only block adds no rule
    }
    return ok;
}

std::string Stylesheet::text() const {
    std::string s;
    if (!variables_.empty()) { s += ":root {\n"; for (const auto& [k, v] : variables_) s += "  " + k + ": " + v + ";\n"; s += "}\n"; }
    auto write_rule = [&](const Rule& r, const char* indent) {
        s += indent;
        for (std::size_t i = 0; i < r.selectors.size(); ++i) { if (i > 0) s += ", "; s += r.selectors[i].text(); }
        s += " {\n";
        for (const Declaration& d : r.declarations) s += std::string(indent) + "  " + d.property + ": " + d.value + ";\n";
        s += std::string(indent) + "}\n";
    };
    for (const Rule& r : rules_) if (r.media < 0) write_rule(r, "");
    for (std::size_t m = 0; m < media_.size(); ++m) {
        s += "@media " + media_[m].text + " {\n";
        for (const MediaVariables& mv : media_variables_) if (mv.media == static_cast<int>(m)) { s += "  :root {\n"; for (const auto& [k, v] : mv.values) s += "    " + k + ": " + v + ";\n"; s += "  }\n"; }
        for (const Rule& r : rules_) if (r.media == static_cast<int>(m)) write_rule(r, "  ");
        s += "}\n";
    }
    return s;
}

// ---- media conditions -------------------------------------------------------------------------------------------

namespace {
std::string lower_text(std::string_view s) { std::string out(s); for (char& c : out) { if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); else if (c == '_') c = '-'; } return out; }
bool known_media_feature(std::string_view n) { return n == "safe-area" || n == "profile" || n == "platform" || n == "size" || n == "locale" || n == "dir" || n == "direction" || n == "min-width" || n == "max-width" || n == "min-height" || n == "max-height"; }
bool keyword_at(std::string_view s, std::string_view word) { return s.starts_with(word) && (s.size() == word.size() || s[word.size()] == ' ' || s[word.size()] == '(' || s[word.size()] == '\t' || s[word.size()] == '\n'); }
bool language_matches(const std::string& locale, const std::string& range) {
    if (range == "*") return !locale.empty();
    return locale == range || (locale.size() > range.size() && locale.compare(0, range.size(), range) == 0 && locale[range.size()] == '-');
}
bool feature_matches(const MediaFeature& f, const MediaContext& c) {
    const std::string locale = lower_text(c.locale), profile = lower_text(c.profile), platform = lower_text(c.platform);
    for (const std::string& v : f.values) {
        if (f.name == "profile" && v == profile) return true;
        if (f.name == "platform" && v == platform) return true;
        if (f.name == "size" && v == c.size_class()) return true;
        if (f.name == "safe-area") {
            const Insets& a = c.safe_area;
            if (v == (a == Insets{} ? "none" : "inset")) return true;
            if ((v == "top" && a.top > 0) || (v == "right" && a.right > 0) ||
                (v == "bottom" && a.bottom > 0) || (v == "left" && a.left > 0)) return true;
        }
        if (f.name == "locale" && language_matches(locale, v)) return true;
        if ((f.name == "dir" || f.name == "direction") && ((v == "rtl" && c.right_to_left) || (v == "ltr" && !c.right_to_left))) return true;
        if (f.name.starts_with("min-") || f.name.starts_with("max-")) {
            double read = 0;
            std::size_t used = 0;
            const float limit = core::json::read_leading_number(v, read, used) ? static_cast<float>(read) : 0.0f;
            const float value = f.name.ends_with("width") ? c.width : c.height;
            if (f.name.starts_with("min-") ? value >= limit : value <= limit) return true;
        }
    }
    return false;
}
}  // namespace

MediaContext platform_media_context() {
    MediaContext c;
    const platform::AdapterInfo& a = platform::adapter();
    c.profile = a.handheld_mode ? "handheld" : a.console ? "console" : "desktop";
    c.platform = std::string(platform::platform_name(a.platform));
    return c;
}

bool parse_media_condition(std::string_view text, MediaCondition& out, std::string& error) {
    out = MediaCondition{};
    out.text = std::string(trim(text));
    if (out.text.empty()) { error = "empty media condition"; return false; }
    // queries are separated by commas outside parentheses
    std::vector<std::string_view> parts;
    int depth = 0;
    std::size_t start = 0;
    const std::string_view all = out.text;
    for (std::size_t i = 0; i <= all.size(); ++i) {
        if (i < all.size() && all[i] == '(') ++depth;
        else if (i < all.size() && all[i] == ')') --depth;
        if (i == all.size() || (all[i] == ',' && depth == 0)) { parts.push_back(trim(all.substr(start, i - start))); start = i + 1; }
    }
    for (std::string_view q : parts) {
        MediaQuery query;
        if (q.empty()) { error = "empty media query"; return false; }
        if (keyword_at(q, "not")) { query.negated = true; q = trim(q.substr(3)); }
        while (!q.empty()) {
            if (keyword_at(q, "and")) { q = trim(q.substr(3)); continue; }
            if (q.front() != '(') { error = "expected '(' in '" + std::string(q) + "'"; return false; }
            const std::size_t close = q.find(')');
            if (close == std::string_view::npos) { error = "missing ')'"; return false; }
            const std::string_view inner = q.substr(1, close - 1);
            const std::size_t colon = inner.find(':');
            if (colon == std::string_view::npos) { error = "expected 'feature: value' in '" + std::string(inner) + "'"; return false; }
            MediaFeature feature;
            feature.name = lower_text(trim(inner.substr(0, colon)));
            if (!known_media_feature(feature.name)) { error = "unknown media feature '" + feature.name + "'"; return false; }
            const std::string_view values = inner.substr(colon + 1);
            std::size_t vs = 0;
            while (vs <= values.size()) {
                std::size_t end = values.find_first_of(",|", vs);
                if (end == std::string_view::npos) end = values.size();
                const std::string_view v = trim(values.substr(vs, end - vs));
                if (!v.empty()) feature.values.push_back(lower_text(v));
                vs = end + 1;
            }
            if (feature.values.empty()) { error = "no value for '" + feature.name + "'"; return false; }
            query.features.push_back(std::move(feature));
            q = trim(q.substr(close + 1));
        }
        if (query.features.empty()) { error = "empty media query"; return false; }
        out.queries.push_back(std::move(query));
    }
    return true;
}

bool media_matches(const MediaCondition& condition, const MediaContext& context) {
    for (const MediaQuery& q : condition.queries) {
        bool all = true;
        for (const MediaFeature& f : q.features) if (!feature_matches(f, context)) { all = false; break; }
        if (all != q.negated) return true;
    }
    return false;
}

}  // namespace jage::ui
