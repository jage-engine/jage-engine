#include "jage/ui/stylesheet.hpp"

#include <algorithm>
#include <cstdlib>

#include "jage/core/json.hpp"
#include "jage/platform/adapter.hpp"
#include "jage/ui/vocabulary.hpp"

namespace jage::ui {
namespace {
std::string_view trim(std::string_view s) { while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\n' || s.front() == '\r')) s.remove_prefix(1); while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\n' || s.back() == '\r')) s.remove_suffix(1); return s; }
bool is_ident(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80; }
bool parse_pseudo(std::string_view p, std::uint8_t& bits) {
    const std::uint8_t bit = word_value(pseudo_classes(), p, 0);
    bits |= bit;
    return bit != 0;
}
// The sheet without its comments, whose line ends stay. `open`: where a comment without an end begins, which takes the rest; npos without one.
std::string strip_comments(std::string_view s, std::size_t& open) {
    std::string out;
    out.reserve(s.size());
    open = std::string_view::npos;
    for (std::size_t i = 0; i < s.size();) {
        if (!s.substr(i).starts_with("/*")) { out.push_back(s[i++]); continue; }
        const std::size_t end = s.find("*/", i + 2);
        if (end == std::string_view::npos) { open = i; break; }
        out.append(static_cast<std::size_t>(std::count(s.begin() + static_cast<std::ptrdiff_t>(i), s.begin() + static_cast<std::ptrdiff_t>(end), '\n')), '\n');
        i = end + 2;
    }
    return out;
}
// Where the byte `at` of the text without comments stands in the sheet.
std::size_t with_comments(std::string_view s, std::size_t at) {
    std::size_t kept = 0;
    for (std::size_t i = 0; i < s.size();) {
        if (!s.substr(i).starts_with("/*")) { if (kept++ == at) return i; ++i; continue; }
        const std::size_t end = s.find("*/", i + 2);
        if (end == std::string_view::npos) return i;
        kept += static_cast<std::size_t>(std::count(s.begin() + static_cast<std::ptrdiff_t>(i), s.begin() + static_cast<std::ptrdiff_t>(end), '\n'));
        if (kept > at) return i;
        i = end + 2;
    }
    return s.size();
}
}  // namespace

TextPlace sheet_place(std::string_view sheet, std::size_t at) { return text_place(sheet, with_comments(sheet, at)); }

TextPlace text_place(std::string_view text, std::size_t at) noexcept {
    TextPlace place;
    for (const char c : text.substr(0, at)) {
        if (c == '\n') { ++place.line; place.column = 1; }
        else if ((static_cast<unsigned char>(c) & 0xC0u) != 0x80u) ++place.column;  // a character of several bytes counts once
    }
    return place;
}

std::string_view issue_kind_name(IssueKind kind) noexcept {
    switch (kind) {
        case IssueKind::Syntax: return "syntax";
        case IssueKind::Element: return "element";
        case IssueKind::Attribute: return "attribute";
        case IssueKind::Value: return "value";
        case IssueKind::Property: return "property";
        case IssueKind::Selector: return "selector";
        case IssueKind::Class: return "class";
        case IssueKind::Term: return "term";
        case IssueKind::File: return "file";
    }
    return "syntax";
}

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
        for (const WordValue& w : pseudo_classes()) if ((p.pseudo & w.value) != 0) s.append(":").append(w.name);
        if (p.type.empty() && p.name.empty() && p.classes.empty() && p.pseudo == 0) s += "*";
    }
    return s;
}

bool parse_selector(std::string_view given, Selector& out, std::string& error, std::vector<std::size_t>* at) {
    out = Selector{};
    if (at != nullptr) at->clear();
    const std::string_view text = trim(given);
    const std::size_t indent = text.empty() ? 0 : static_cast<std::size_t>(text.data() - given.data());
    const auto fault = [&](std::string message, std::size_t where) {
        error = std::move(message);
        if (at != nullptr) at->push_back(indent + where);
        return false;
    };
    if (text.empty()) return fault("empty selector", 0);
    std::size_t i = 0;
    bool pending_child = false;
    while (i < text.size()) {
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        if (i < text.size() && text[i] == '>') { pending_child = true; ++i; continue; }
        if (i >= text.size()) break;
        SimpleSelector part;
        const std::size_t begins = i;
        bool any = false;
        while (i < text.size() && text[i] != ' ' && text[i] != '\t' && text[i] != '>') {
            const char c = text[i];
            if (c == '*') { part.type.clear(); ++i; any = true; continue; }
            if (c == '#' || c == '.' || c == ':') {
                ++i;
                const std::size_t start = i;
                while (i < text.size() && is_ident(text[i])) ++i;
                const std::string_view ident = text.substr(start, i - start);
                if (ident.empty()) return fault("selector: empty identifier after '" + std::string(1, c) + "'", start - 1);
                if (c == '#') part.name = std::string(ident);
                else if (c == '.') part.classes.emplace_back(ident);
                else if (!parse_pseudo(ident, part.pseudo)) return fault("selector: unknown pseudo-class :" + std::string(ident), start - 1);
                any = true;
                continue;
            }
            if (is_ident(c)) { const std::size_t start = i; while (i < text.size() && is_ident(text[i])) ++i; part.type = std::string(text.substr(start, i - start)); any = true; continue; }
            return fault("selector: unexpected '" + std::string(1, c) + "'", i);
        }
        if (!any) continue;
        if (!out.parts.empty()) out.child_combinator.push_back(pending_child);
        out.parts.push_back(std::move(part));
        if (at != nullptr) at->push_back(indent + begins);
        pending_child = false;
    }
    if (out.parts.empty()) return fault("empty selector", 0);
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

std::vector<DeclarationText> declaration_texts(std::string_view text) {
    std::vector<DeclarationText> out;
    for (std::size_t start = 0; start < text.size();) {
        const std::size_t semi = std::min(text.find(';', start), text.size());
        const std::string_view item = trim(text.substr(start, semi - start));
        start = semi + 1;
        if (item.empty()) continue;
        const std::size_t colon = item.find(':');
        if (colon == std::string_view::npos) out.push_back({item, {}});
        else out.push_back({trim(item.substr(0, colon)), trim(item.substr(colon + 1))});
        if (colon != std::string_view::npos && out.back().value.data() == nullptr) out.back().value = item.substr(item.size());
    }
    return out;
}

namespace {
Declaration declaration_of(const DeclarationText& text, const std::map<std::string, std::string>& variables) {
    Declaration d;
    d.property = std::string(text.property);
    d.value = substitute_variables(text.value, variables);
    if (text.value.find("var(") != std::string_view::npos) d.source = std::string(text.value);
    return d;
}
std::string no_colon(std::string_view item) { return "declaration without ':' : " + std::string(item); }
}  // namespace

std::vector<Declaration> parse_declarations(std::string_view text, const std::map<std::string, std::string>& variables, std::vector<StyleIssue>& issues, int line) {
    std::vector<Declaration> out;
    for (const DeclarationText& t : declaration_texts(text)) {
        if (t.value.data() == nullptr) issues.push_back(StyleIssue{line, no_colon(t.property)});
        else out.push_back(declaration_of(t, variables));
    }
    return out;
}

// one parse of a sheet: its text, that text without comments, and where what it finds goes
namespace {
std::string_view raw_style_value(std::string_view property, std::string_view value) {
    const auto* info = property_info(property);
    const bool color = info && info->syntax.contains("<color>");
    for (std::size_t i = 0; i < value.size(); ++i) {
        if (i && is_ident(value[i - 1])) continue;
        const auto rest = value.substr(i);
        if (color) for (const auto& entry : color_names()) {
            if (rest.starts_with(entry.name) && (rest.size() == entry.name.size() || !is_ident(rest[entry.name.size()])))
                return rest.substr(0, entry.name.size());
        }
        if (rest.starts_with("rgb(") || rest.starts_with("rgba(")) return rest.substr(0, rest.find('(') + 1);
        if (rest.starts_with('#')) {
            std::size_t n = 1;
            while (n < rest.size() && std::string_view("0123456789abcdefABCDEF").contains(rest[n])) ++n;
            if (n >= 4) return rest.substr(0, n);
        }
        const auto offset = rest.starts_with('-') || rest.starts_with('+') ? 1u : 0u;
        const auto start = rest.substr(offset);
        const auto n = start.find_first_not_of("0123456789.");
        if (n != 0 && n != std::string_view::npos && start.substr(n).starts_with("px") && start.substr(0, n) != "0")
            return rest.substr(0, offset + n + 2);
    }
    return {};
}
}  // namespace

struct Stylesheet::Reading {
    std::string_view given, text;
    std::vector<StyleIssue>& issues;
    std::vector<SheetSelector>* selectors = nullptr;
    std::string_view extension_scope;
    std::size_t counted = 0;
    int line = 1;
    [[nodiscard]] std::size_t offset(const char* at) const { return static_cast<std::size_t>(at - text.data()); }
    // the line of a byte at or behind the one asked for last
    int line_of(const char* at) {
        const std::string_view passed = text.substr(counted, offset(at) - counted);
        line += static_cast<int>(std::count(passed.begin(), passed.end(), '\n'));
        counted = offset(at);
        return line;
    }
    void issue(const char* at, std::string message, IssueKind kind = IssueKind::Syntax, std::string property = {}) const {
        const TextPlace p = sheet_place(given, offset(at));
        issues.push_back(StyleIssue{p.line, std::move(message), p.column, kind, std::move(property)});
    }
};

bool Stylesheet::parse(std::string_view source_in, std::vector<StyleIssue>& issues, std::string_view name, std::vector<SheetSelector>* selectors, std::string_view extension_scope) {
    name_ = std::string(name);
    content_hash_ = core::content_hash(source_in);
    if (selectors != nullptr) selectors->clear();
    std::size_t open_comment = 0;
    const std::string source = strip_comments(source_in, open_comment);
    Reading reading{source_in, source, issues, selectors, extension_scope};
    valid_ = parse_block(reading, source, -1, static_cast<std::uint32_t>(rules_.size()));
    if (open_comment != std::string_view::npos) {
        const TextPlace p = text_place(source_in, open_comment);
        issues.push_back(StyleIssue{p.line, "unterminated comment", p.column});
        valid_ = false;
    }
    return valid_;
}

bool Stylesheet::parse_block(Reading& reading, std::string_view source, int media, std::uint32_t base_order) {
    std::size_t i = 0;
    bool ok = true;
    while (i < source.size()) {
        const std::size_t open = source.find('{', i);
        // a statement without a block (@import, a stray ';' or '}') costs itself alone
        if (const std::size_t end = source.find_first_of(";}", i); end != std::string_view::npos && end < open) {
            const std::string_view statement = trim(source.substr(i, end - i));
            const bool at_rule = statement.starts_with("@"), brace = source[end] == '}' && !at_rule;
            std::string message = at_rule ? "at-rules are not supported: " : brace ? "a '}' closes no block" : "text outside a rule: ";
            if (!brace) message += statement;
            else if (!statement.empty()) message.append(" after ").append(statement);
            reading.issue(brace || statement.empty() ? source.data() + end : statement.data(), std::move(message));
            ok = false;
            i = end + 1;
            continue;
        }
        if (open == std::string_view::npos) {
            if (const std::string_view rest = trim(source.substr(i)); !rest.empty()) { reading.issue(rest.data(), "text after the last rule"); ok = false; }
            break;
        }
        const std::string_view head = trim(source.substr(i, open - i));
        const char* const head_at = head.empty() ? source.data() + open : head.data();
        int depth = 1;
        std::size_t close = open + 1;
        for (; close < source.size() && depth > 0; ++close) { if (source[close] == '{') ++depth; else if (source[close] == '}') { if (--depth == 0) break; } }
        if (close >= source.size()) { reading.issue(source.data() + open, "unterminated block"); return false; }
        const std::string_view body = source.substr(open + 1, close - open - 1);
        i = close + 1;
        if (head.starts_with("@media") && (head.size() == 6 || head[6] == ' ' || head[6] == '(' || head[6] == '\t' || head[6] == '\n')) {
            if (media >= 0) { reading.issue(head_at, "@media rules cannot be nested"); ok = false; continue; }
            MediaCondition condition;
            std::string error;
            if (!parse_media_condition(head.substr(6), condition, error)) { reading.issue(head_at, "@media: " + error); ok = false; continue; }
            media_.push_back(std::move(condition));
            if (!parse_block(reading, body, static_cast<int>(media_.size()) - 1, base_order)) ok = false;
            continue;
        }
        if (head.starts_with("@")) { reading.issue(head_at, "at-rules are not supported: " + std::string(head)); ok = false; continue; }
        // variables: inside :root or any rule, "--name: value"; inside @media they belong to that condition
        Rule rule;
        rule.order = base_order + static_cast<std::uint32_t>(rules_.size());
        rule.media = media;
        const std::vector<DeclarationText> texts = declaration_texts(body);
        for (const DeclarationText& t : texts) {
            if (!t.property.starts_with("--") || t.value.data() == nullptr) continue;
            if (!reading.extension_scope.empty()) {
                reading.issue(t.property.data(), "use an editor token instead of defining " + std::string(t.property));
                ok = false;
                continue;
            }
            const std::string key(t.property), value(t.value);
            rule.variables.emplace_back(key, value);
            if (media < 0) { variables_[key] = value; continue; }
            MediaVariables* target = nullptr;
            for (MediaVariables& mv : media_variables_) if (mv.media == media) target = &mv;
            if (target == nullptr) { media_variables_.push_back(MediaVariables{media, {}}); target = &media_variables_.back(); }
            target->values[key] = value;
        }
        for (std::size_t start = 0; start <= head.size();) {
            const std::size_t comma = std::min(head.find(',', start), head.size());
            Selector sel;
            std::string error;
            std::vector<std::size_t> at;
            const std::string_view text = head.substr(start, comma - start);
            if (!parse_selector(text, sel, error, &at)) { reading.issue(text.empty() ? head_at : text.data() + at.back(), error, IssueKind::Selector); ok = false; }
            else {
                if (reading.selectors != nullptr) {
                    for (std::size_t& part : at) part += reading.offset(text.data());
                    reading.selectors->push_back(SheetSelector{sel, std::move(at)});
                }
                if (!reading.extension_scope.empty()) {
                    SimpleSelector scope;
                    scope.classes.emplace_back(reading.extension_scope);
                    sel.parts.insert(sel.parts.begin(), std::move(scope));
                    sel.child_combinator.insert(sel.child_combinator.begin(), false);
                }
                rule.selectors.push_back(std::move(sel));
            }
            start = comma + 1;
        }
        rule.compiled.reserve(texts.size());
        for (const DeclarationText& t : texts) {
            if (t.property.starts_with("--")) continue;
            if (t.value.data() == nullptr) { reading.issue(t.property.data(), no_colon(t.property)); continue; }
            if (!reading.extension_scope.empty()) {
                if (const auto raw = raw_style_value(t.property, t.value); !raw.empty()) {
                    reading.issue(raw.data(), "replace " + std::string(raw) + " with an editor token using var(--name)", IssueKind::Value, std::string(t.property));
                    ok = false;
                    continue;
                }
            }
            Declaration d = declaration_of(t, variables_);
            CompiledDeclaration cd;
            const bool has_var = !d.source.empty();
            std::string note;
            if (compile_declaration(d.property, has_var ? d.source : d.value, has_var, cd, rule.compiled_strings, rule.compiled_transitions, &note, &rule.compiled_extras)) {
                if (!note.empty()) reading.issue(t.value.data(), std::move(note), IssueKind::Value);
                if (has_var) cd.data.var.line = reading.line_of(t.property.data());
                rule.compiled.push_back(cd);
                if (cd.property == PropertyId::Transition) rule.last_transition = static_cast<std::uint32_t>(rule.compiled.size());
            } else {
                const bool known = parse_property_id(d.property) != PropertyId::Unknown;
                reading.issue(known ? t.value.data() : t.property.data(), "unknown declaration " + d.property + ": " + d.value, known ? IssueKind::Value : IssueKind::Property, d.property);
            }
            rule.declarations.push_back(std::move(d));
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
bool known_media_feature(std::string_view n) { return std::ranges::find(media_features(), n, &MediaFeatureInfo::name) != media_features().end(); }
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
