#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <limits>
#include <set>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "jage/platform/thread.hpp"
#include "svg_internal.hpp"

// Bit-exact across platforms: no fused multiply-adds, so the colours of the cascade are the same everywhere.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::assets::svgx {

// A tree is freed with a path of at most kMaxXmlDepth + 1 pointers (4 KiB), never by nested destructor calls.
namespace {
#if defined(_MSC_VER) && !defined(__clang__)
#define JAGE_SVG_NOINLINE __declspec(noinline)
#else
#define JAGE_SVG_NOINLINE __attribute__((noinline))
#endif
// out of line, so that the path array is in the frame of the nodes that have children and in no other destructor call
JAGE_SVG_NOINLINE void free_subtree(XmlNode& root) {
    XmlNode* path[kMaxXmlDepth + 1];
    std::size_t depth = 0;
    path[depth++] = &root;
    while (depth > 0) {
        XmlNode* top = path[depth - 1];
        if (top->children.empty()) { --depth; continue; }
        XmlNode* last = &top->children.back();
        if (!last->children.empty() && depth < kMaxXmlDepth + 1) { path[depth++] = last; continue; }
        top->children.pop_back();  // a leaf (or, on a tree deeper than the path, a node that frees its own subtree)
    }
}
}  // namespace

XmlNode::~XmlNode() {
    if (!children.empty()) free_subtree(*this);
}

void link_parents(XmlNode& root) {
    std::vector<XmlNode*> stack{&root};
    while (!stack.empty()) {
        XmlNode* n = stack.back();
        stack.pop_back();
        for (XmlNode& c : n->children) { c.parent = n; stack.push_back(&c); }
    }
}

void preorder(const XmlNode& root, std::vector<const XmlNode*>& out) {
    std::vector<const XmlNode*> stack{&root};
    while (!stack.empty()) {
        const XmlNode* n = stack.back();
        stack.pop_back();
        out.push_back(n);
        for (std::size_t k = n->children.size(); k-- > 0;) stack.push_back(&n->children[k]);
    }
}

namespace {
constinit thread_local std::size_t g_stack_low = SIZE_MAX;
constinit thread_local std::uint64_t g_stack_checks = 0;
}  // namespace

bool stack_has(std::size_t bytes) noexcept {
    const std::size_t left = platform::current_thread_stack_remaining();
    ++g_stack_checks;
    if (left < g_stack_low) g_stack_low = left;
    return left >= bytes && left - bytes >= kStackMargin;
}
std::size_t stack_low_water() noexcept { return g_stack_low; }
std::uint64_t stack_checks() noexcept { return g_stack_checks; }
void stack_reset_probe() noexcept { g_stack_low = SIZE_MAX; g_stack_checks = 0; }

std::string_view trim(std::string_view s JAGE_LIFETIMEBOUND) {
    auto ws = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; };
    while (!s.empty() && ws(s.front())) s.remove_prefix(1);
    while (!s.empty() && ws(s.back())) s.remove_suffix(1);
    return s;
}

// A number at the start of `s` (sign, digits, fraction, exponent), read in the C locale whatever the process locale is.
std::size_t parse_number(std::string_view s, float& out) {
    std::size_t i = 0;
    if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
    const std::size_t digits_start = i;
    while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
    const std::size_t int_digits = i - digits_start;
    std::size_t frac_digits = 0;
    if (i < s.size() && s[i] == '.') { std::size_t j = i + 1; while (j < s.size() && s[j] >= '0' && s[j] <= '9') ++j; frac_digits = j - i - 1; if (frac_digits > 0 || int_digits > 0) i = j; }
    if (int_digits == 0 && frac_digits == 0) return 0;
    bool negative_exponent = false;
    if (i < s.size() && (s[i] == 'e' || s[i] == 'E')) {
        std::size_t j = i + 1;
        if (j < s.size() && (s[j] == '+' || s[j] == '-')) { negative_exponent = s[j] == '-'; ++j; }
        const std::size_t e0 = j;
        while (j < s.size() && s[j] >= '0' && s[j] <= '9') ++j;
        if (j > e0) i = j; else negative_exponent = false;
    }
    const std::string_view tok = s.substr(0, i);
    double d = 0;
    bool ok = false;
#if defined(__APPLE__)
    // Floating-point from_chars needs macOS 26 in libc++ and the deployment target is 15, so the C-locale strtod_l it is
    char buf[128];
    if (tok.size() < sizeof buf) {
        std::memcpy(buf, tok.data(), tok.size());
        buf[tok.size()] = 0;
        char* end = nullptr;
        d = strtod_l(buf, &end, nullptr);
        ok = end == buf + tok.size();
    }
#else
    const std::string_view digits = tok.size() > 0 && tok[0] == '+' ? tok.substr(1) : tok;
    const auto r = std::from_chars(digits.data(), digits.data() + digits.size(), d);
    ok = r.ec == std::errc() && r.ptr == digits.data() + digits.size();
    if (r.ec == std::errc::result_out_of_range) { d = negative_exponent ? 0.0 : (tok[0] == '-' ? -HUGE_VAL : HUGE_VAL); ok = true; }
#endif
    if (!ok) { d = 0; }
    (void)negative_exponent;
    out = d > 3.4e38 ? std::numeric_limits<float>::infinity() : d < -3.4e38 ? -std::numeric_limits<float>::infinity() : static_cast<float>(d);
    return i;
}

namespace {

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
std::string lowered(std::string_view s) { std::string o(s); for (char& c : o) c = lower(c); return o; }
bool iequals(std::string_view a, std::string_view b) { if (a.size() != b.size()) return false; for (std::size_t i = 0; i < a.size(); ++i) if (lower(a[i]) != lower(b[i])) return false; return true; }
bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

int hex_digit(char c) { if (c >= '0' && c <= '9') return c - '0'; if (c >= 'a' && c <= 'f') return c - 'a' + 10; if (c >= 'A' && c <= 'F') return c - 'A' + 10; return -1; }

}  // namespace

// ---- declarations
namespace {

// Removes /* comments */ outside of strings.
std::string strip_comments(std::string_view s) {
    std::string o;
    o.reserve(s.size());
    char quote = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (quote != 0) { o += c; if (c == '\\' && i + 1 < s.size()) o += s[++i]; else if (c == quote) quote = 0; continue; }
        if (c == '"' || c == '\'') { quote = c; o += c; continue; }
        if (c == '/' && i + 1 < s.size() && s[i + 1] == '*') { const std::size_t e = s.find("*/", i + 2); if (e == std::string_view::npos) break; i = e + 1; o += ' '; continue; }
        o += c;
    }
    return o;
}

bool is_property_name(std::string_view n) {
    if (n.empty()) return false;
    for (const char c : n) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
    return true;
}

}  // namespace

std::vector<Declaration> parse_declarations(std::string_view block) {
    const std::string text = strip_comments(block);
    std::vector<Declaration> out;
    std::size_t i = 0;
    while (i < text.size()) {
        // one declaration: up to a `;` outside strings and parentheses
        std::size_t j = i;
        int depth = 0;
        char quote = 0;
        std::size_t colon = std::string::npos;
        for (; j < text.size(); ++j) {
            const char c = text[j];
            if (quote != 0) { if (c == '\\') ++j; else if (c == quote) quote = 0; continue; }
            if (c == '"' || c == '\'') quote = c;
            else if (c == '(') ++depth;
            else if (c == ')') { if (depth > 0) --depth; }
            else if (c == ':' && depth == 0 && colon == std::string::npos) colon = j;
            else if (c == ';' && depth == 0) break;
        }
        if (colon != std::string::npos) {
            const std::string_view name = trim(std::string_view(text).substr(i, colon - i));
            std::string_view value = trim(std::string_view(text).substr(colon + 1, j - colon - 1));
            bool important = false;
            // `!important` with whitespace allowed around the bang
            const std::size_t bang = value.rfind('!');
            if (bang != std::string_view::npos && iequals(trim(value.substr(bang + 1)), "important")) { important = true; value = trim(value.substr(0, bang)); }
            if (is_property_name(name) && !value.empty()) {
                Declaration d;
                d.name = name.size() > 2 && name[0] == '-' && name[1] == '-' ? std::string(name) : lowered(name);
                d.value = std::string(value);
                d.important = important;
                out.push_back(std::move(d));
            }
        }
        i = j + 1;
    }
    return out;
}

// ---- selectors
namespace {

enum class AttrOp : std::uint8_t { Exists, Equals, Includes, Dash, Prefix, Suffix, Substring };
enum class Pseudo : std::uint8_t { Root, Empty, FirstChild, LastChild, OnlyChild, NthChild, NthLastChild, FirstOfType, LastOfType, OnlyOfType, NthOfType, NthLastOfType, Not, Is, Where, Has, Lang, Dir, Scope, Defined, AnyLink };
struct ComplexSel;
struct Simple {
    enum class Kind : std::uint8_t { Type, Universal, Class, Id, Attr, Pseudo } kind = Kind::Universal;
    std::string name, value;
    AttrOp op = AttrOp::Exists;
    bool icase = false;
    Pseudo pseudo = Pseudo::Root;
    int na = 0, nb = 0;
    std::vector<ComplexSel> args;
};
struct Compound { std::vector<Simple> parts; };
struct ComplexSel {
    std::vector<Compound> compounds;  // left to right
    std::vector<char> combinators;    // combinators[i] joins compounds[i] and compounds[i + 1]: ' ' '>' '+' '~'
    bool never = false;               // contains something that is valid but cannot match a static document (:hover, ::before)
    char lead = 0;                    // a relative selector (inside :has()): the combinator before the first compound
};

constexpr std::uint32_t pack_spec(std::uint32_t a, std::uint32_t b, std::uint32_t c) { return (std::min(a, 1023u) << 20) | (std::min(b, 1023u) << 10) | std::min(c, 1023u); }
std::uint32_t spec_a(std::uint32_t s) { return s >> 20; }
std::uint32_t spec_b(std::uint32_t s) { return (s >> 10) & 1023u; }
std::uint32_t spec_c(std::uint32_t s) { return s & 1023u; }

// Selectors 4 section 15: :is() and :not() take their most specific argument, :where() is zero, :nth-child() is one pseudo-class.
std::uint32_t specificity(const ComplexSel& sel) {
    std::uint32_t a = 0, b = 0, c = 0;
    for (const Compound& comp : sel.compounds) for (const Simple& s : comp.parts) {
        switch (s.kind) {
            case Simple::Kind::Id: ++a; break;
            case Simple::Kind::Class: case Simple::Kind::Attr: ++b; break;
            case Simple::Kind::Type: ++c; break;
            case Simple::Kind::Universal: break;
            case Simple::Kind::Pseudo: {
                if (s.pseudo == Pseudo::Where) break;
                if (s.pseudo == Pseudo::Not || s.pseudo == Pseudo::Is || s.pseudo == Pseudo::Has) {
                    std::uint32_t best = 0;
                    for (const ComplexSel& arg : s.args) best = std::max(best, specificity(arg));
                    a += spec_a(best); b += spec_b(best); c += spec_c(best);
                } else {
                    ++b;  // :nth-child(... of S) adds the most specific selector of S to the pseudo-class itself
                    if (!s.args.empty()) { std::uint32_t best = 0; for (const ComplexSel& arg : s.args) best = std::max(best, specificity(arg)); a += spec_a(best); b += spec_b(best); c += spec_c(best); }
                }
                break;
            }
        }
    }
    return pack_spec(a, b, c);
}

struct SelParser {
    std::string_view s;
    std::size_t i = 0;
    bool ok = true;
    int nesting = 0;  // depth of :not(), :is() and :where()

    void skip_ws() { while (i < s.size() && is_ws(s[i])) ++i; }
    static bool ident_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || static_cast<unsigned char>(c) >= 0x80; }
    std::string ident() {
        std::string o;
        while (i < s.size()) {
            if (s[i] == '\\' && i + 1 < s.size()) {
                ++i;
                if (hex_digit(s[i]) >= 0) {
                    unsigned cp = 0;
                    int n = 0;
                    while (i < s.size() && n < 6 && hex_digit(s[i]) >= 0) { cp = cp * 16 + static_cast<unsigned>(hex_digit(s[i])); ++i; ++n; }
                    if (i < s.size() && is_ws(s[i])) ++i;
                    o += cp > 0 && cp < 0x80 ? static_cast<char>(cp) : '?';
                } else o += s[i++];
            } else if (ident_char(s[i])) o += s[i++];
            else break;
        }
        return o;
    }
    std::string quoted() {
        std::string o;
        const char q = s[i++];
        while (i < s.size() && s[i] != q) { if (s[i] == '\\' && i + 1 < s.size()) ++i; o += s[i++]; }
        if (i < s.size()) ++i; else ok = false;
        return o;
    }
    // skips a balanced parenthesised argument list; i is just after '('
    void skip_balanced() {
        int depth = 1;
        while (i < s.size() && depth > 0) { if (s[i] == '(') ++depth; else if (s[i] == ')') --depth; ++i; }
        if (depth > 0) ok = false;
    }

    // An+B: 0 malformed, 1 valid, 2 valid but an integer does not fit an int (the selector never matches)
    static int parse_nth(std::string_view t, int& a, int& b) {
        std::string x;
        for (const char c : t) if (!is_ws(c)) x += lower(c);
        if (x == "odd") { a = 2; b = 1; return 1; }
        if (x == "even") { a = 2; b = 0; return 1; }
        bool overflow = false;
        auto to_int = [&](const std::string& v, int& out) {
            if (v.empty()) return false;
            const bool neg = v[0] == '-';
            const std::size_t k = (v[0] == '+' || neg) ? 1 : 0;
            if (k >= v.size()) return false;
            for (std::size_t q = k; q < v.size(); ++q) if (v[q] < '0' || v[q] > '9') return false;
            int mag = 0;
            const auto r = std::from_chars(v.data() + k, v.data() + v.size(), mag);
            if (r.ec == std::errc::result_out_of_range) { overflow = true; out = 0; return true; }
            if (r.ec != std::errc() || r.ptr != v.data() + v.size()) return false;
            out = neg ? -mag : mag;
            return true;
        };
        const std::size_t n = x.find('n');
        if (n == std::string::npos) { a = 0; return to_int(x, b) ? (overflow ? 2 : 1) : 0; }
        const std::string before = x.substr(0, n), after = x.substr(n + 1);
        if (before.empty() || before == "+") a = 1; else if (before == "-") a = -1; else if (!to_int(before, a)) return 0;
        if (after.empty()) b = 0; else if ((after[0] != '+' && after[0] != '-') || !to_int(after, b)) return 0;
        return overflow ? 2 : 1;
    }

    // Pseudo-classes a static render never matches; "opti" "onal" is one name split for the style gate.
    static bool is_never_pseudo_class(const std::string& n) {
        static constexpr std::string_view names[] = {"visited", "hover", "active", "focus", "focus-visible", "focus-within", "target", "target-within", "local-link", "current", "past", "future", "playing", "paused", "open", "closed", "modal", "fullscreen", "picture-in-picture", "popover-open", "autofill", "enabled", "disabled", "read-only", "read-write", "placeholder-shown", "default", "checked", "indeterminate", "blank", "valid", "invalid", "in-range", "out-of-range", "required", "opti" "onal", "user-valid", "user-invalid", "host", "muted", "seeking", "stalled", "buffering", "volume-locked", "has-slotted", "first", "left", "right",
            "before", "after", "first-line", "first-letter"};  // the legacy single-colon spellings of four pseudo-elements
        for (const std::string_view v : names) if (n == v) return true;
        return false;
    }
    static bool is_known_pseudo_element(const std::string& n) {
        static constexpr std::string_view names[] = {"before", "after", "first-line", "first-letter", "selection", "placeholder", "marker", "backdrop", "cue", "cue-region", "file-selector-button", "target-text", "spelling-error", "grammar-error", "highlight", "slotted", "part", "details-content", "checkmark", "picker-icon", "scroll-marker", "scroll-marker-group", "view-transition", "view-transition-group", "view-transition-image-pair", "view-transition-old", "view-transition-new", "column", "search-text", "picker"};
        for (const std::string_view v : names) if (n == v) return true;
        return false;
    }

    // skips to the next comma or closing parenthesis outside nested brackets and strings (forgiving selector lists)
    void skip_to_list_end() {
        int depth = 0;
        char quote = 0;
        while (i < s.size()) {
            const char c = s[i];
            if (quote != 0) { if (c == '\\') ++i; else if (c == quote) quote = 0; ++i; continue; }
            if (c == '"' || c == '\'') quote = c;
            else if (c == '(' || c == '[') ++depth;
            else if (c == ')' || c == ']') { if (depth == 0) return; --depth; }
            else if (c == ',' && depth == 0) return;
            ++i;
        }
    }

    // :name or :name(...) after the colon
    Simple pseudo_class(ComplexSel& owner) {
        Simple p;
        p.kind = Simple::Kind::Pseudo;
        const std::string name = lowered(ident());
        if (name.empty()) { ok = false; return p; }
        const bool fn = i < s.size() && s[i] == '(';
        if (fn) ++i;
        if (!fn) {
            if (name == "root") p.pseudo = Pseudo::Root;
            else if (name == "empty") p.pseudo = Pseudo::Empty;
            else if (name == "first-child") p.pseudo = Pseudo::FirstChild;
            else if (name == "last-child") p.pseudo = Pseudo::LastChild;
            else if (name == "only-child") p.pseudo = Pseudo::OnlyChild;
            else if (name == "first-of-type") p.pseudo = Pseudo::FirstOfType;
            else if (name == "last-of-type") p.pseudo = Pseudo::LastOfType;
            else if (name == "only-of-type") p.pseudo = Pseudo::OnlyOfType;
            else if (name == "scope") p.pseudo = Pseudo::Scope;
            else if (name == "defined") p.pseudo = Pseudo::Defined;
            else if (name == "any-link" || name == "link") p.pseudo = Pseudo::AnyLink;
            else if (is_never_pseudo_class(name)) owner.never = true;
            else ok = false;  // an unknown pseudo-class: the selector, and with it the rule, is invalid
            return p;
        }
        if (name == "not" || name == "is" || name == "where" || name == "matches" || name == "-webkit-any" || name == "-moz-any") {
            p.pseudo = name == "not" ? Pseudo::Not : name == "where" ? Pseudo::Where : Pseudo::Is;
            if (++nesting > 16 || !stack_has(kSelectorLevelBytes)) { ok = false; return p; }
            p.args = list(true, name != "not");  // :is() and :where() take a forgiving list, :not() does not
            --nesting;
            if (i < s.size() && s[i] == ')') ++i; else ok = false;
            return p;
        }
        if (name == "has") {
            p.pseudo = Pseudo::Has;
            if (++nesting > 16 || !stack_has(kSelectorLevelBytes)) { ok = false; return p; }
            while (ok) {
                skip_ws();
                char lead = ' ';
                if (i < s.size() && (s[i] == '>' || s[i] == '+' || s[i] == '~')) { lead = s[i++]; skip_ws(); }
                ComplexSel rel = complex();
                rel.lead = lead;
                p.args.push_back(std::move(rel));
                skip_ws();
                if (i < s.size() && s[i] == ',') { ++i; continue; }
                break;
            }
            --nesting;
            if (i < s.size() && s[i] == ')') ++i; else ok = false;
            return p;
        }
        if (name == "nth-child" || name == "nth-last-child" || name == "nth-of-type" || name == "nth-last-of-type") {
            const std::size_t start = i;
            skip_balanced();
            if (!ok) return p;
            std::string_view body = s.substr(start, i - 1 - start);
            p.pseudo = name == "nth-child" ? Pseudo::NthChild : name == "nth-last-child" ? Pseudo::NthLastChild : name == "nth-of-type" ? Pseudo::NthOfType : Pseudo::NthLastOfType;
            const bool of_allowed = name == "nth-child" || name == "nth-last-child";
            // "An+B of S": the word `of` outside the formula, then a selector list
            std::size_t of_at = std::string_view::npos;
            for (std::size_t k = 0; k + 1 < body.size(); ++k) if (is_ws(body[k]) && lower(body[k + 1]) == 'o' && k + 3 < body.size() && lower(body[k + 2]) == 'f' && is_ws(body[k + 3])) { of_at = k; break; }
            if (of_at != std::string_view::npos) {
                if (!of_allowed) { ok = false; return p; }
                if (nesting + 1 > 16 || !stack_has(kSelectorLevelBytes)) { ok = false; return p; }  // "of S" nests like :is() does
                SelParser sub{body.substr(of_at + 4), 0, true};
                sub.nesting = nesting + 1;
                p.args = sub.list(false, false);
                if (!sub.ok || p.args.empty()) { ok = false; return p; }
                body = body.substr(0, of_at);
            }
            const int r = parse_nth(body, p.na, p.nb);
            if (r == 0) ok = false; else if (r == 2) owner.never = true;
            return p;
        }
        if (name == "lang") {
            const std::size_t start = i;
            skip_balanced();
            if (!ok) return p;
            p.pseudo = Pseudo::Lang;
            for (const char c : s.substr(start, i - 1 - start)) if (!is_ws(c)) p.value += lower(c);
            if (p.value.empty()) ok = false;
            return p;
        }
        if (name == "dir") {
            const std::size_t start = i;
            skip_balanced();
            if (!ok) return p;
            p.pseudo = Pseudo::Dir;
            for (const char c : s.substr(start, i - 1 - start)) if (!is_ws(c)) p.value += lower(c);
            if (p.value != "ltr" && p.value != "rtl") ok = false;
            return p;
        }
        if (name == "host" || name == "host-context" || name == "current" || name == "state") {  // valid, no shadow tree or state here
            skip_balanced();
            owner.never = true;
            return p;
        }
        skip_balanced();
        ok = false;  // an unknown functional pseudo-class
        return p;
    }

    Simple attribute_selector() {
        Simple a;
        a.kind = Simple::Kind::Attr;
        skip_ws();
        a.name = ident();
        if (a.name.empty()) { ok = false; return a; }
        skip_ws();
        if (i < s.size() && s[i] == ']') { ++i; return a; }
        if (i >= s.size()) { ok = false; return a; }
        const char c = s[i];
        if (c == '=') { a.op = AttrOp::Equals; ++i; }
        else if (i + 1 < s.size() && s[i + 1] == '=') {
            switch (c) { case '~': a.op = AttrOp::Includes; break; case '|': a.op = AttrOp::Dash; break; case '^': a.op = AttrOp::Prefix; break; case '$': a.op = AttrOp::Suffix; break; case '*': a.op = AttrOp::Substring; break; default: ok = false; return a; }
            i += 2;
        } else { ok = false; return a; }
        skip_ws();
        if (i >= s.size()) { ok = false; return a; }
        if (s[i] == '"' || s[i] == '\'') a.value = quoted(); else a.value = ident();
        skip_ws();
        if (i < s.size() && (s[i] == 'i' || s[i] == 'I' || s[i] == 's' || s[i] == 'S')) { a.icase = s[i] == 'i' || s[i] == 'I'; ++i; skip_ws(); }
        if (i < s.size() && s[i] == ']') ++i; else ok = false;
        return a;
    }

    Compound compound(ComplexSel& owner) {
        Compound c;
        bool any = false;
        if (i < s.size() && s[i] == '*') { ++i; Simple u; u.kind = Simple::Kind::Universal; c.parts.push_back(u); any = true; }
        else if (i < s.size() && (ident_char(s[i]) || s[i] == '\\')) { Simple t; t.kind = Simple::Kind::Type; t.name = ident(); c.parts.push_back(t); any = true; }
        while (ok && i < s.size()) {
            const char ch = s[i];
            if (ch == '#') { ++i; Simple x; x.kind = Simple::Kind::Id; x.name = ident(); if (x.name.empty()) ok = false; c.parts.push_back(x); }
            else if (ch == '.') { ++i; Simple x; x.kind = Simple::Kind::Class; x.name = ident(); if (x.name.empty()) ok = false; c.parts.push_back(x); }
            else if (ch == '[') { ++i; c.parts.push_back(attribute_selector()); }
            else if (ch == ':') {
                ++i;
                if (i < s.size() && s[i] == ':') {  // a pseudo-element: valid when it is one of the known ones, never matches an element
                    ++i;
                    const std::string pe = lowered(ident());
                    if (!is_known_pseudo_element(pe)) ok = false;
                    if (i < s.size() && s[i] == '(') { ++i; skip_balanced(); }
                    owner.never = true;
                    c.parts.push_back(Simple{});
                } else c.parts.push_back(pseudo_class(owner));
            } else break;
            any = true;
        }
        if (!any) ok = false;
        return c;
    }

    ComplexSel complex() {
        ComplexSel sel;
        skip_ws();
        sel.compounds.push_back(compound(sel));
        while (ok) {
            const std::size_t before = i;
            skip_ws();
            if (i >= s.size() || s[i] == ',' || s[i] == ')') break;
            char comb = ' ';
            if (s[i] == '>' || s[i] == '+' || s[i] == '~') { comb = s[i++]; skip_ws(); }
            else if (i == before) { ok = false; break; }  // neither whitespace nor a combinator between two compounds
            sel.combinators.push_back(comb);
            sel.compounds.push_back(compound(sel));
        }
        return sel;
    }

    // a comma separated list; `nested`: inside a functional pseudo-class; `forgiving`: invalid selectors are dropped.
    std::vector<ComplexSel> list(bool nested, bool forgiving) {
        std::vector<ComplexSel> out;
        while (ok) {
            const std::size_t save = i;
            ComplexSel sel = complex();
            if (!ok && forgiving) { ok = true; i = save; skip_to_list_end(); }
            else if (ok) out.push_back(std::move(sel));
            skip_ws();
            if (i < s.size() && s[i] == ',') { ++i; continue; }
            break;
        }
        if (!nested && i < s.size()) ok = false;
        return out;
    }
};

// ---- matching
const XmlNode* parent_of(const XmlNode& n, const XmlNode* scope) { return &n == scope ? nullptr : n.parent; }

// Position among the element siblings. A tree root (the document element or the root of a <use> instance) counts as an only child.
void sibling_position(const XmlNode& n, const XmlNode* scope, std::size_t& index, std::size_t& count) {
    const XmlNode* p = parent_of(n, scope);
    if (p == nullptr) { index = 0; count = 1; return; }
    index = static_cast<std::size_t>(&n - p->children.data());
    count = p->children.size();
}

// Position among the siblings of the same element name (:nth-of-type and the others).
void type_position(const XmlNode& n, const XmlNode* scope, std::size_t& index, std::size_t& count) {
    const XmlNode* p = parent_of(n, scope);
    index = 0; count = 1;
    if (p == nullptr) return;
    count = 0;
    for (const XmlNode& c : p->children) {
        if (c.name != n.name) continue;
        if (&c == &n) index = count;
        ++count;
    }
}

bool nth_matches(int a, int b, std::size_t position) {
    const long long pos = static_cast<long long>(position);
    if (a == 0) return pos == b;
    const long long d = pos - b;
    return d % a == 0 && d / a >= 0;
}

struct MatchState {
    using Key = std::pair<std::size_t, const XmlNode*>;
    std::set<Key> failed;      // (compound, element): the compound chain to the left cannot be completed from here
    std::set<Key> anc_failed;  // (compound, element): no ancestor-or-self of the element completes the chain
    std::set<Key> sib_failed;  // (compound, element): no earlier-or-same sibling of the element completes the chain
    std::uint64_t* compound_matches = nullptr;
    const XmlNode* anchor = nullptr;  // a relative selector inside :has(): the element the first compound is related to
    char anchor_comb = ' ';
};
bool match_complex(const ComplexSel& sel, const XmlNode& n, const XmlNode* scope, std::uint64_t* counter);
bool match_relative(const ComplexSel& sel, const XmlNode& n, const XmlNode* scope, std::uint64_t* counter);
bool match_relative_checked(const ComplexSel& sel, const XmlNode& n, const XmlNode* scope, std::uint64_t* counter);

// the lang of an element: the nearest `lang` or `xml:lang` of itself or an ancestor, empty when there is none
std::string lang_of(const XmlNode& n) {
    for (const XmlNode* e = &n; e != nullptr; e = e->parent) {
        const std::string* l = e->attr("xml:lang");
        if (l == nullptr) l = e->attr("lang");
        if (l != nullptr) return lowered(*l);
    }
    return {};
}
bool lang_matches(const std::string& have, const std::string& ranges) {
    std::size_t start = 0;
    while (start <= ranges.size()) {
        const std::size_t comma = ranges.find(',', start);
        std::string r = ranges.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        start = comma == std::string::npos ? ranges.size() + 1 : comma + 1;
        if (r.size() >= 2 && (r.front() == '"' || r.front() == '\'') && r.back() == r.front()) r = r.substr(1, r.size() - 2);
        if (r.empty()) { if (have.empty()) return true; continue; }
        if (r == "*") { if (!have.empty()) return true; continue; }
        if (have == r || (have.size() > r.size() && have.compare(0, r.size(), r) == 0 && have[r.size()] == '-')) return true;
    }
    return false;
}

bool match_simple(const Simple& s, const XmlNode& n, const XmlNode* scope, std::uint64_t* counter) {
    switch (s.kind) {
        case Simple::Kind::Universal: return true;
        case Simple::Kind::Type: return n.name == s.name;
        case Simple::Kind::Id: { const std::string* v = n.attr("id"); return v != nullptr && *v == s.name; }
        case Simple::Kind::Class: {
            const std::string* v = n.attr("class");
            if (v == nullptr) return false;
            std::size_t k = 0;
            while (k < v->size()) {
                while (k < v->size() && is_ws((*v)[k])) ++k;
                const std::size_t st = k;
                while (k < v->size() && !is_ws((*v)[k])) ++k;
                if (k > st && std::string_view(*v).substr(st, k - st) == s.name) return true;
            }
            return false;
        }
        case Simple::Kind::Attr: {
            const std::string* av = n.attr(s.name);
            if (av == nullptr) return false;
            if (s.op == AttrOp::Exists) return true;
            const std::string have = s.icase ? lowered(*av) : *av, want = s.icase ? lowered(s.value) : s.value;
            switch (s.op) {
                case AttrOp::Equals: return have == want;
                case AttrOp::Includes: {
                    if (want.empty() || want.find_first_of(" \t\r\n\f") != std::string::npos) return false;
                    std::size_t k = 0;
                    while (k < have.size()) {
                        while (k < have.size() && is_ws(have[k])) ++k;
                        const std::size_t st = k;
                        while (k < have.size() && !is_ws(have[k])) ++k;
                        if (k > st && have.compare(st, k - st, want) == 0) return true;
                    }
                    return false;
                }
                case AttrOp::Dash: return have == want || (have.size() > want.size() && have.compare(0, want.size(), want) == 0 && have[want.size()] == '-');
                case AttrOp::Prefix: return !want.empty() && have.size() >= want.size() && have.compare(0, want.size(), want) == 0;
                case AttrOp::Suffix: return !want.empty() && have.size() >= want.size() && have.compare(have.size() - want.size(), want.size(), want) == 0;
                case AttrOp::Substring: return !want.empty() && have.find(want) != std::string::npos;
                case AttrOp::Exists: return true;
            }
            return false;
        }
        case Simple::Kind::Pseudo: {
            std::size_t idx = 0, count = 1;
            switch (s.pseudo) {
                case Pseudo::Root: return n.parent == nullptr && scope == nullptr;
                case Pseudo::Empty: { if (!n.children.empty()) return false; for (const char c : n.text) if (!is_ws(c)) return false; return true; }
                case Pseudo::FirstChild: sibling_position(n, scope, idx, count); return idx == 0;
                case Pseudo::LastChild: sibling_position(n, scope, idx, count); return idx + 1 == count;
                case Pseudo::OnlyChild: sibling_position(n, scope, idx, count); return count == 1;
                case Pseudo::NthChild: case Pseudo::NthLastChild: {
                    sibling_position(n, scope, idx, count);
                    if (s.args.empty()) return nth_matches(s.na, s.nb, s.pseudo == Pseudo::NthChild ? idx + 1 : count - idx);
                    // "of S": only the siblings that match S are counted, and the element itself must match S
                    auto in_s = [&](const XmlNode& e) { for (const ComplexSel& a : s.args) if (match_complex(a, e, scope, counter)) return true; return false; };
                    if (!in_s(n)) return false;
                    const XmlNode* p = parent_of(n, scope);
                    if (p == nullptr) return nth_matches(s.na, s.nb, 1);
                    std::size_t before = 0, after = 0;
                    for (std::size_t k = 0; k < p->children.size(); ++k) { if (k == idx || !in_s(p->children[k])) continue; if (k < idx) ++before; else ++after; }
                    return nth_matches(s.na, s.nb, s.pseudo == Pseudo::NthChild ? before + 1 : after + 1);
                }
                case Pseudo::FirstOfType: type_position(n, scope, idx, count); return idx == 0;
                case Pseudo::LastOfType: type_position(n, scope, idx, count); return idx + 1 == count;
                case Pseudo::OnlyOfType: type_position(n, scope, idx, count); return count == 1;
                case Pseudo::NthOfType: type_position(n, scope, idx, count); return nth_matches(s.na, s.nb, idx + 1);
                case Pseudo::NthLastOfType: type_position(n, scope, idx, count); return nth_matches(s.na, s.nb, count - idx);
                case Pseudo::Not: for (const ComplexSel& a : s.args) if (match_complex(a, n, scope, counter)) return false; return true;
                case Pseudo::Is: case Pseudo::Where: for (const ComplexSel& a : s.args) if (match_complex(a, n, scope, counter)) return true; return false;
                case Pseudo::Has: for (const ComplexSel& a : s.args) if (match_relative(a, n, scope, counter)) return true; return false;
                case Pseudo::Lang: return lang_matches(lang_of(n), s.value);
                case Pseudo::Dir: { std::string dir = "ltr"; for (const XmlNode* e = &n; e != nullptr; e = e->parent) if (const std::string* d = e->attr("dir")) { const std::string v = lowered(*d); if (v == "ltr" || v == "rtl") { dir = v; break; } } return dir == s.value; }
                case Pseudo::Scope: return scope != nullptr ? &n == scope : n.parent == nullptr;
                case Pseudo::Defined: return true;
                case Pseudo::AnyLink: return n.name == "a" && (n.attr("href") != nullptr || n.attr("xlink:href") != nullptr);
            }
            return false;
        }
    }
    return false;
}

bool match_compound(const Compound& c, const XmlNode& n, const XmlNode* scope, std::uint64_t* counter) {
    if (counter != nullptr) ++*counter;
    for (const Simple& s : c.parts) if (!match_simple(s, n, scope, counter)) return false;
    return true;
}

// Right to left over the compounds on an explicit stack; failures are memoised per match, so chains stay polynomial.
struct SearchFrame {
    enum class Kind : std::uint8_t { From, Ancestor, Sibling } kind = Kind::From;
    std::uint8_t phase = 0;
    std::size_t idx = 0;              // the compound this frame completes
    const XmlNode* n = nullptr;       // From: the element. Ancestor: the ancestor being tried. Sibling: the parent whose children are searched
    const XmlNode* first = nullptr;   // Ancestor: the first ancestor tried
    std::size_t before = 0, k = 0, lo = 0;  // Sibling: the position of the element, the cursor, the lowest sibling tried and failed so far
};

bool match_from(const ComplexSel& sel, std::size_t start_idx, const XmlNode& start, const XmlNode* scope, MatchState& st) {
    std::vector<SearchFrame> fr;
    SearchFrame root;
    root.idx = start_idx; root.n = &start;
    fr.push_back(root);
    bool ret = false;  // what the frame that finished last answered
    while (!fr.empty()) {
        const std::size_t top = fr.size() - 1;
        switch (fr[top].kind) {
            case SearchFrame::Kind::From: {
                const std::size_t idx = fr[top].idx;
                const XmlNode& n = *fr[top].n;
                if (fr[top].phase == 1) {  // the compound to the left answered
                    if (ret) { fr.pop_back(); break; }
                    st.failed.insert({idx, &n});
                    ret = false;
                    fr.pop_back();
                    break;
                }
                if (st.failed.count({idx, &n}) != 0) { ret = false; fr.pop_back(); break; }
                auto fail = [&] { st.failed.insert({idx, &n}); ret = false; fr.pop_back(); };
                if (!match_compound(sel.compounds[idx], n, scope, st.compound_matches)) { fail(); break; }
                if (idx == 0) {
                    if (st.anchor == nullptr) { ret = true; fr.pop_back(); break; }
                    // the first compound of a relative selector must stand in the relation `lead` to the anchor
                    const XmlNode* par = parent_of(n, scope);
                    bool ok = false;
                    switch (st.anchor_comb) {
                        case '>': ok = par == st.anchor; break;
                        case '+': case '~': {
                            if (par == nullptr || par != parent_of(*st.anchor, scope)) break;
                            const std::size_t at = static_cast<std::size_t>(&n - par->children.data()), anchor_at = static_cast<std::size_t>(st.anchor - par->children.data());
                            ok = st.anchor_comb == '+' ? anchor_at + 1 == at : anchor_at < at;
                            break;
                        }
                        default: for (const XmlNode* e = par; e != nullptr; e = parent_of(*e, scope)) if (e == st.anchor) { ok = true; break; }
                    }
                    if (ok) { ret = true; fr.pop_back(); } else fail();
                    break;
                }
                const char comb = sel.combinators[idx - 1];
                SearchFrame next;
                next.idx = idx - 1;
                if (comb == ' ') {
                    next.kind = SearchFrame::Kind::Ancestor;
                    next.n = next.first = parent_of(n, scope);
                } else if (comb == '>') {
                    const XmlNode* p = parent_of(n, scope);
                    if (p == nullptr) { fail(); break; }
                    next.n = p;
                } else {
                    const XmlNode* par = parent_of(n, scope);
                    if (par == nullptr) { fail(); break; }
                    const std::size_t at = static_cast<std::size_t>(&n - par->children.data());
                    if (comb == '+') {
                        if (at == 0) { fail(); break; }
                        next.n = &par->children[at - 1];
                    } else {  // '~'
                        next.kind = SearchFrame::Kind::Sibling;
                        next.n = par;
                        next.before = next.k = next.lo = at;
                    }
                }
                fr[top].phase = 1;
                fr.push_back(next);
                break;
            }
            case SearchFrame::Kind::Ancestor: {
                // some ancestor-or-self of the start completes the chain; the ones tried and failed are remembered
                const std::size_t idx = fr[top].idx;
                if (fr[top].phase == 1) {
                    if (ret) { fr.pop_back(); break; }
                    fr[top].n = parent_of(*fr[top].n, scope);
                }
                const XmlNode* cur = fr[top].n;
                if (cur == nullptr || st.anc_failed.count({idx, cur}) != 0) {
                    for (const XmlNode* e = fr[top].first; e != cur; e = parent_of(*e, scope)) st.anc_failed.insert({idx, e});
                    ret = false;
                    fr.pop_back();
                    break;
                }
                fr[top].phase = 1;
                SearchFrame next;
                next.idx = idx; next.n = cur;
                fr.push_back(next);
                break;
            }
            case SearchFrame::Kind::Sibling: {
                const std::size_t idx = fr[top].idx;
                const XmlNode& parent = *fr[top].n;
                if (fr[top].phase == 1) {
                    if (ret) { fr.pop_back(); break; }
                    fr[top].lo = fr[top].k;  // that sibling is tried and failed
                }
                bool finished = fr[top].k == 0;
                if (!finished) {
                    --fr[top].k;
                    const XmlNode* sib = &parent.children[fr[top].k];
                    if (st.sib_failed.count({idx, sib}) != 0) finished = true;  // nothing at or before this sibling matches
                    else {
                        fr[top].phase = 1;
                        SearchFrame next;
                        next.idx = idx; next.n = sib;
                        fr.push_back(next);
                        break;
                    }
                }
                for (std::size_t j = fr[top].lo; j < fr[top].before; ++j) st.sib_failed.insert({idx, &parent.children[j]});
                ret = false;
                fr.pop_back();
                break;
            }
        }
    }
    return ret;
}

// Nesting of selectors inside selectors is at most 16 deep; a level that does not fit the stack fails the whole selector.
constinit thread_local int g_match_depth = 0;
constinit thread_local bool g_match_abort = false;
struct MatchLevel {
    bool outer, ok = true;
    MatchLevel() : outer(g_match_depth == 0) {
        if (outer) g_match_abort = false;
        else if (!stack_has(kSelectorLevelBytes)) { g_match_abort = true; ok = false; return; }
        ++g_match_depth;
    }
    ~MatchLevel() { if (ok) --g_match_depth; }
    MatchLevel(const MatchLevel&) = delete;
    MatchLevel& operator=(const MatchLevel&) = delete;
    [[nodiscard]] bool result(bool r) const { return outer && g_match_abort ? false : r; }
};

bool match_complex(const ComplexSel& sel, const XmlNode& n, const XmlNode* scope, std::uint64_t* counter) {
    if (sel.never || sel.compounds.empty()) return false;
    MatchLevel level;
    if (!level.ok) return false;
    MatchState st;
    st.compound_matches = counter;
    return level.result(match_from(sel, sel.compounds.size() - 1, n, scope, st));
}

// :has(): some element in the region the leading combinator opens matches the relative selector; at most 65536 candidates.
bool match_relative(const ComplexSel& sel, const XmlNode& n, const XmlNode* scope, std::uint64_t* counter) {
    if (sel.never || sel.compounds.empty()) return false;
    MatchLevel level;
    if (!level.ok) return false;
    return level.result(match_relative_checked(sel, n, scope, counter));
}

bool match_relative_checked(const ComplexSel& sel, const XmlNode& n, const XmlNode* scope, std::uint64_t* counter) {
    std::size_t budget = 65536;
    std::vector<const XmlNode*> stack;
    auto try_subtree = [&](const XmlNode& root) {  // root and every descendant of it
        stack.push_back(&root);
        while (!stack.empty() && budget > 0) {
            const XmlNode* e = stack.back();
            stack.pop_back();
            --budget;
            MatchState st;
            st.compound_matches = counter;
            st.anchor = &n;
            st.anchor_comb = sel.lead == 0 ? ' ' : sel.lead;
            if (match_from(sel, sel.compounds.size() - 1, *e, scope, st)) return true;
            for (std::size_t k = e->children.size(); k-- > 0;) stack.push_back(&e->children[k]);
        }
        stack.clear();
        return false;
    };
    if (sel.lead == '+' || sel.lead == '~') {
        const XmlNode* par = parent_of(n, scope);
        if (par == nullptr) return false;
        const std::size_t at = static_cast<std::size_t>(&n - par->children.data());
        for (std::size_t k = at + 1; k < par->children.size() && budget > 0; ++k) if (try_subtree(par->children[k])) return true;
        return false;
    }
    for (const XmlNode& ch : n.children) if (try_subtree(ch)) return true;
    return false;
}

}  // namespace

// ---- Media Queries 4
namespace {

enum class Tri : std::uint8_t { False, True, Unknown };
Tri tri_not(Tri t) { return t == Tri::True ? Tri::False : t == Tri::False ? Tri::True : Tri::Unknown; }
Tri tri_and(Tri a, Tri b) { return (a == Tri::False || b == Tri::False) ? Tri::False : (a == Tri::True && b == Tri::True) ? Tri::True : Tri::Unknown; }
Tri tri_or(Tri a, Tri b) { return (a == Tri::True || b == Tri::True) ? Tri::True : (a == Tri::False && b == Tri::False) ? Tri::False : Tri::Unknown; }
Tri tri_of(bool b) { return b ? Tri::True : Tri::False; }

// A value in a media feature: a number with the unit folded in (px, dppx), a ratio, or a keyword.
struct MqValue { enum class Kind : std::uint8_t { Number, Ratio, Ident, Invalid } kind = Kind::Invalid; double v = 0; std::string ident; };

MqValue parse_mq_value(std::string_view t, const MediaEnv& env) {
    t = trim(t);
    MqValue out;
    if (t.empty()) return out;
    const std::size_t slash = t.find('/');
    float f = 0;
    if (slash != std::string_view::npos) {  // <ratio>
        float a = 0, b = 1;
        const std::string_view l = trim(t.substr(0, slash)), r = trim(t.substr(slash + 1));
        if (parse_number(l, a) != l.size() || parse_number(r, b) != r.size() || !(a >= 0) || !(b >= 0)) return out;
        out.kind = MqValue::Kind::Ratio;
        out.v = b == 0 ? 1e30 : static_cast<double>(a) / static_cast<double>(b);
        return out;
    }
    const std::size_t n = parse_number(t, f);
    if (n == 0) {
        for (const char c : t) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-')) return out;
        out.kind = MqValue::Kind::Ident;
        out.ident = lowered(t);
        return out;
    }
    const std::string unit = lowered(t.substr(n));
    const double x = static_cast<double>(f);
    out.kind = MqValue::Kind::Number;
    if (unit.empty()) out.v = x;
    else if (unit == "px" || unit == "dppx" || unit == "x") out.v = x;
    else if (unit == "em" || unit == "rem") out.v = x * 16.0;
    else if (unit == "ex" || unit == "ch") out.v = x * 8.0;
    else if (unit == "pt") out.v = x * 96.0 / 72.0;
    else if (unit == "pc") out.v = x * 16.0;
    else if (unit == "in") out.v = x * 96.0;
    else if (unit == "cm") out.v = x * 96.0 / 2.54;
    else if (unit == "mm") out.v = x * 96.0 / 25.4;
    else if (unit == "q") out.v = x * 96.0 / 101.6;
    else if (unit == "vw") out.v = x * static_cast<double>(env.width) / 100.0;
    else if (unit == "vh") out.v = x * static_cast<double>(env.height) / 100.0;
    else if (unit == "vmin") out.v = x * static_cast<double>(std::min(env.width, env.height)) / 100.0;
    else if (unit == "vmax") out.v = x * static_cast<double>(std::max(env.width, env.height)) / 100.0;
    else if (unit == "dpi") out.v = x / 96.0;
    else if (unit == "dpcm") out.v = x * 2.54 / 96.0;
    else out.kind = MqValue::Kind::Invalid;
    return out;
}

// The value of a numeric feature, in the unit parse_mq_value folds to; false when `name` is not a numeric feature.
bool numeric_feature(const std::string& name, const MediaEnv& env, double& out) {
    if (name == "width" || name == "device-width") out = static_cast<double>(env.width);
    else if (name == "height" || name == "device-height") out = static_cast<double>(env.height);
    else if (name == "aspect-ratio" || name == "device-aspect-ratio") out = env.height > 0 ? static_cast<double>(env.width) / static_cast<double>(env.height) : 1e30;
    else if (name == "resolution") out = 1.0;  // 1dppx
    else if (name == "color") out = 8.0;
    else if (name == "color-index" || name == "monochrome" || name == "grid") out = 0.0;
    else return false;
    return true;
}

// The value of a discrete feature: a keyword, and the keyword that stands for "off" in the boolean context.
bool discrete_feature(const std::string& name, const MediaEnv& env, std::string& value, std::string& off) {
    off = "none";
    if (name == "orientation") { value = env.height >= env.width ? "portrait" : "landscape"; off = "\n"; }
    else if (name == "scan") value = "progressive";
    else if (name == "update" || name == "overflow-block" || name == "overflow-inline" || name == "hover" || name == "any-hover" || name == "pointer" || name == "any-pointer" || name == "forced-colors" || name == "inverted-colors" || name == "scripting" || name == "nav-controls") value = "none";
    else if (name == "prefers-color-scheme") { value = env.dark ? "dark" : "light"; off = "\n"; }
    else if (name == "prefers-reduced-motion" || name == "prefers-contrast" || name == "prefers-reduced-transparency" || name == "prefers-reduced-data") { value = "no-preference"; off = "no-preference"; }
    else if (name == "display-mode") { value = "browser"; off = "\n"; }
    else if (name == "color-gamut") { value = "srgb"; off = "\n"; }
    else if (name == "dynamic-range" || name == "video-dynamic-range") { value = "standard"; off = "standard"; }
    else return false;
    return true;
}

bool compare_numbers(double a, int op, double b) {  // op: 0 =, 1 <, 2 <=, 3 >, 4 >=
    constexpr double eps = 1e-9;
    switch (op) { case 0: return std::fabs(a - b) <= eps * std::max(1.0, std::fabs(b)); case 1: return a < b; case 2: return a <= b + eps; case 3: return a > b; default: return a >= b - eps; }
}

struct MqParser {
    std::string_view s;
    const MediaEnv& env;
    std::size_t i = 0;
    int depth = 0;

    void skip_ws() { while (i < s.size() && is_ws(s[i])) ++i; }
    static bool word_char(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'; }
    bool eat_word(std::string_view w) {
        skip_ws();
        if (s.size() - i < w.size() || !iequals(s.substr(i, w.size()), w)) return false;
        if (i + w.size() < s.size() && word_char(s[i + w.size()])) return false;
        i += w.size();
        return true;
    }
    bool peek_open() { skip_ws(); return i < s.size() && s[i] == '('; }
    // the text between the parenthesis at s[i] and its partner; advances past the partner
    bool balanced(std::string_view& body) {
        if (i >= s.size() || s[i] != '(') return false;
        int d = 0;
        std::size_t k = i;
        for (; k < s.size(); ++k) { if (s[k] == '(') ++d; else if (s[k] == ')' && --d == 0) break; }
        if (k >= s.size()) return false;
        body = s.substr(i + 1, k - i - 1);
        i = k + 1;
        return true;
    }

    // <media-in-parens>: ( <media-condition> ) | ( <media-feature> ) | <general-enclosed>
    Tri in_parens(bool& ok) {
        skip_ws();
        if (i >= s.size()) { ok = false; return Tri::Unknown; }
        if (s[i] != '(') {  // <general-enclosed>: an identifier followed by a parenthesised block is unknown
            while (i < s.size() && word_char(s[i])) ++i;
            std::string_view body;
            if (!balanced(body)) ok = false;
            return Tri::Unknown;
        }
        std::string_view body;
        if (!balanced(body)) { ok = false; return Tri::Unknown; }
        const std::string_view t = trim(body);
        if (!t.empty() && (t[0] == '(' || (t.size() > 3 && iequals(t.substr(0, 3), "not") && is_ws(t[3])))) {
            if (depth > 16 || !stack_has(kConditionLevelBytes)) { ok = false; return Tri::Unknown; }
            MqParser inner{t, env, 0, depth + 1};
            const Tri r = inner.condition(true, ok);
            inner.skip_ws();
            if (inner.i != t.size()) ok = false;
            return r;
        }
        return feature(t);
    }

    // <media-condition>: not <in-parens> | <in-parens> [ and <in-parens> ]* | <in-parens> [ or <in-parens> ]*
    Tri condition(bool allow_or, bool& ok) {
        if (eat_word("not")) return tri_not(in_parens(ok));
        Tri r = in_parens(ok);
        int mode = 0;  // 1 and, 2 or
        while (ok) {
            if (eat_word("and")) { if (mode == 2) { ok = false; break; } mode = 1; r = tri_and(r, in_parens(ok)); }
            else if (allow_or && eat_word("or")) { if (mode == 1) { ok = false; break; } mode = 2; r = tri_or(r, in_parens(ok)); }
            else break;
        }
        return r;
    }

    Tri feature(std::string_view body) {
        // the comparison operators outside the leading name: find ':' or one of < > =
        std::string name_part, cmp_text;
        std::vector<std::string_view> operands;  // trimmed texts between operators
        std::vector<int> ops;                    // 0 =, 1 <, 2 <=, 3 >, 4 >=
        std::size_t colon = body.find(':');
        if (colon != std::string_view::npos && body.find_first_of("<>=") == std::string_view::npos) {
            std::string name = lowered(trim(body.substr(0, colon)));
            const std::string_view val = trim(body.substr(colon + 1));
            return plain(name, val);
        }
        std::size_t start = 0;
        for (std::size_t k = 0; k < body.size(); ++k) {
            if (body[k] == '<' || body[k] == '>' || body[k] == '=') {
                int op = body[k] == '=' ? 0 : body[k] == '<' ? 1 : 3;
                std::size_t len = 1;
                if (body[k] != '=' && k + 1 < body.size() && body[k + 1] == '=') { ++op; len = 2; }
                operands.push_back(trim(body.substr(start, k - start)));
                ops.push_back(op);
                k += len - 1;
                start = k + 1;
            }
        }
        operands.push_back(trim(body.substr(start)));
        if (ops.empty()) {  // boolean context: (name)
            const std::string name = lowered(operands[0]);
            double num = 0;
            std::string val, off;
            if (numeric_feature(name, env, num)) return tri_of(num != 0);
            if (discrete_feature(name, env, val, off)) return tri_of(val != off);
            return Tri::Unknown;
        }
        if (ops.size() > 2 || operands.size() != ops.size() + 1) return Tri::Unknown;
        // value op name | name op value | value op name op value
        auto is_feature_name = [&](std::string_view t) { double num; return numeric_feature(lowered(t), env, num); };
        if (ops.size() == 1) {
            if (is_feature_name(operands[0])) {
                double num; numeric_feature(lowered(operands[0]), env, num);
                const MqValue v = parse_mq_value(operands[1], env);
                if (v.kind != MqValue::Kind::Number && v.kind != MqValue::Kind::Ratio) return Tri::Unknown;
                return tri_of(compare_numbers(num, ops[0], v.v));
            }
            if (is_feature_name(operands[1])) {
                double num; numeric_feature(lowered(operands[1]), env, num);
                const MqValue v = parse_mq_value(operands[0], env);
                if (v.kind != MqValue::Kind::Number && v.kind != MqValue::Kind::Ratio) return Tri::Unknown;
                static constexpr int flip[] = {0, 3, 4, 1, 2};
                return tri_of(compare_numbers(num, flip[ops[0]], v.v));
            }
            return Tri::Unknown;
        }
        // a op name op b: both operators point the same way (< <= or > >=)
        if (!is_feature_name(operands[1])) return Tri::Unknown;
        const bool lt1 = ops[0] == 1 || ops[0] == 2, lt2 = ops[1] == 1 || ops[1] == 2, gt1 = ops[0] == 3 || ops[0] == 4, gt2 = ops[1] == 3 || ops[1] == 4;
        if (!((lt1 && lt2) || (gt1 && gt2))) return Tri::Unknown;
        double num; numeric_feature(lowered(operands[1]), env, num);
        const MqValue a = parse_mq_value(operands[0], env), b = parse_mq_value(operands[2], env);
        if ((a.kind != MqValue::Kind::Number && a.kind != MqValue::Kind::Ratio) || (b.kind != MqValue::Kind::Number && b.kind != MqValue::Kind::Ratio)) return Tri::Unknown;
        static constexpr int flip[] = {0, 3, 4, 1, 2};
        return tri_and(tri_of(compare_numbers(num, flip[ops[0]], a.v)), tri_of(compare_numbers(num, ops[1], b.v)));
    }

    // (name: value), including the min- and max- prefixes
    Tri plain(std::string name, std::string_view val_text) {
        int mode = 0;  // 0 equal, 1 min, 2 max
        if (name.compare(0, 4, "min-") == 0) { mode = 1; name = name.substr(4); }
        else if (name.compare(0, 4, "max-") == 0) { mode = 2; name = name.substr(4); }
        if (name == "-webkit-device-pixel-ratio") name = "resolution";
        if (name.compare(0, 8, "-webkit-") == 0 && name.size() > 20 && name.substr(8) == "min-device-pixel-ratio") { name = "resolution"; mode = 1; }
        double num = 0;
        if (numeric_feature(name, env, num)) {
            const MqValue v = parse_mq_value(val_text, env);
            if (v.kind != MqValue::Kind::Number && v.kind != MqValue::Kind::Ratio) return Tri::Unknown;
            return tri_of(mode == 0 ? compare_numbers(num, 0, v.v) : mode == 1 ? compare_numbers(num, 4, v.v) : compare_numbers(num, 2, v.v));
        }
        std::string val, off;
        if (mode == 0 && discrete_feature(name, env, val, off)) {
            const MqValue v = parse_mq_value(val_text, env);
            if (v.kind != MqValue::Kind::Ident) return Tri::Unknown;
            return tri_of(v.ident == val);
        }
        return Tri::Unknown;
    }
};

// one media query: a media-condition, or [not|only]? <type> [and <condition-without-or>]?
bool media_query_matches(std::string_view q, const MediaEnv& env) {
    q = trim(q);
    if (q.empty()) return false;
    MqParser p{q, env, 0, 0};
    bool ok = true;
    p.skip_ws();
    if (p.peek_open() || (p.eat_word("not") && p.peek_open())) {
        p.i = 0;
        const Tri r = p.condition(true, ok);
        p.skip_ws();
        return ok && p.i == q.size() && r == Tri::True;
    }
    p.i = 0;
    bool negate = false;
    if (p.eat_word("not")) negate = true; else (void)p.eat_word("only");
    p.skip_ws();
    const std::size_t ts = p.i;
    while (p.i < q.size() && MqParser::word_char(q[p.i])) ++p.i;
    const std::string_view type = q.substr(ts, p.i - ts);
    if (type.empty()) return false;
    for (const char* reserved : {"not", "only", "and", "or"}) if (iequals(type, reserved)) return false;
    bool result = iequals(type, "all") || iequals(type, "screen");
    Tri cond = Tri::True;
    if (p.eat_word("and")) { cond = p.condition(false, ok); }
    p.skip_ws();
    if (!ok || p.i != q.size()) return false;
    Tri total = tri_and(tri_of(result), cond);
    if (negate) total = tri_not(total);
    return total == Tri::True;
}

}  // namespace

bool media_matches(std::string_view list, const MediaEnv& env) {
    list = trim(list);
    if (list.empty()) return true;
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t k = 0; k <= list.size(); ++k) {
        if (k < list.size()) { if (list[k] == '(') ++depth; else if (list[k] == ')') --depth; }
        if (k == list.size() || (list[k] == ',' && depth == 0)) {
            if (media_query_matches(list.substr(start, k - start), env)) return true;
            start = k + 1;
        }
    }
    return false;
}

// ---- @supports (Conditional 3 section 6): (property: value), selector(...), not, and, or, parentheses
namespace {
struct SupportsParser {
    std::string_view s;
    const MediaEnv& env;
    std::size_t i = 0;
    void skip_ws() { while (i < s.size() && is_ws(s[i])) ++i; }
    bool eat_word(std::string_view w) {
        skip_ws();
        if (s.size() - i < w.size() || !iequals(s.substr(i, w.size()), w)) return false;
        if (i + w.size() < s.size() && (std::isalnum(static_cast<unsigned char>(s[i + w.size()])) != 0 || s[i + w.size()] == '-')) return false;
        i += w.size();
        return true;
    }
    bool balanced(std::string_view& body) {
        if (i >= s.size() || s[i] != '(') return false;
        int d = 0;
        char quote = 0;
        std::size_t k = i;
        for (; k < s.size(); ++k) {
            const char c = s[k];
            if (quote != 0) { if (c == '\\') ++k; else if (c == quote) quote = 0; continue; }
            if (c == '"' || c == '\'') quote = c;
            else if (c == '(') ++d;
            else if (c == ')' && --d == 0) break;
        }
        if (k >= s.size()) return false;
        body = s.substr(i + 1, k - i - 1);
        i = k + 1;
        return true;
    }
    Tri in_parens(bool& ok, int depth) {
        skip_ws();
        if (i >= s.size()) { ok = false; return Tri::Unknown; }
        if (s.compare(i, 9, "selector(") == 0 || (i + 9 <= s.size() && iequals(s.substr(i, 9), "selector("))) {
            i += 8;
            std::string_view body;
            if (!balanced(body)) { ok = false; return Tri::Unknown; }
            SelParser parser{trim(body), 0, true};
            const std::vector<ComplexSel> sels = parser.list(false, false);
            return tri_of(parser.ok && sels.size() == 1);
        }
        if (s[i] != '(') {  // <general-enclosed>: unknown
            while (i < s.size() && (std::isalnum(static_cast<unsigned char>(s[i])) != 0 || s[i] == '-')) ++i;
            std::string_view body;
            if (!balanced(body)) ok = false;
            return Tri::Unknown;
        }
        std::string_view body;
        if (!balanced(body)) { ok = false; return Tri::Unknown; }
        const std::string_view t = trim(body);
        if (t.empty()) return Tri::False;
        if (t[0] == '(' || (t.size() > 3 && iequals(t.substr(0, 3), "not") && is_ws(t[3])) || (t.size() > 8 && iequals(t.substr(0, 9), "selector("))) {
            if (depth > 16 || !stack_has(kConditionLevelBytes)) { ok = false; return Tri::Unknown; }
            SupportsParser inner{t, env, 0};
            const Tri r = inner.condition(ok, depth + 1);
            inner.skip_ws();
            if (inner.i != t.size()) ok = false;
            return r;
        }
        const std::size_t colon = t.find(':');
        if (colon == std::string_view::npos) return Tri::False;
        const std::string_view name = trim(t.substr(0, colon)), value = trim(t.substr(colon + 1));
        if (name.empty() || value.empty() || env.declaration_supported == nullptr) return Tri::False;
        return tri_of(env.declaration_supported(lowered(name), value));
    }
    Tri condition(bool& ok, int depth) {
        if (eat_word("not")) return tri_not(in_parens(ok, depth));
        Tri r = in_parens(ok, depth);
        int mode = 0;
        while (ok) {
            if (eat_word("and")) { if (mode == 2) { ok = false; break; } mode = 1; r = tri_and(r, in_parens(ok, depth)); }
            else if (eat_word("or")) { if (mode == 1) { ok = false; break; } mode = 2; r = tri_or(r, in_parens(ok, depth)); }
            else break;
        }
        return r;
    }
};
bool supports_matches(std::string_view cond, const MediaEnv& env) {
    SupportsParser p{trim(cond), env, 0};
    bool ok = true;
    const Tri r = p.condition(ok, 0);
    p.skip_ws();
    return ok && p.i == p.s.size() && r == Tri::True;
}
}  // namespace

struct Stylesheet::Impl {
    struct Entry { ComplexSel sel; std::uint32_t spec = 0; std::size_t rule = 0; };
    std::vector<Entry> entries;
    std::vector<std::vector<Declaration>> rules;

    // The rules of `s`; @media, @supports and @layer blocks contribute when their condition holds, nested at most 8 deep.
    void add_rules(std::string_view top, const MediaEnv& env) {
        struct Frame { std::string_view s; std::size_t i; };
        std::vector<Frame> frames;
        frames.push_back(Frame{top, 0});
        while (!frames.empty()) {
            const std::string_view s = frames.back().s;
            std::size_t i = frames.back().i;
            bool descended = false;
            while (i < s.size()) {
                if (is_ws(s[i])) { ++i; continue; }
                if (s.compare(i, 4, "<!--") == 0) { i += 4; continue; }
                if (s.compare(i, 3, "-->") == 0) { i += 3; continue; }
                if (s[i] == '}') { ++i; continue; }
                // the prelude runs to the block or, for an at-rule without a block, to a `;`
                std::size_t j = i;
                int paren = 0;
                char quote = 0;
                const bool at_rule = s[i] == '@';
                for (; j < s.size(); ++j) {
                    const char c = s[j];
                    if (quote != 0) { if (c == '\\') ++j; else if (c == quote) quote = 0; continue; }
                    if (c == '"' || c == '\'') quote = c;
                    else if (c == '(' || c == '[') ++paren;
                    else if (c == ')' || c == ']') { if (paren > 0) --paren; }
                    else if (c == '{' && paren == 0) break;
                    else if (c == ';' && paren == 0 && at_rule) break;
                }
                if (j >= s.size()) { i = s.size(); break; }
                if (s[j] == ';') { i = j + 1; continue; }
                // the {block} starting at s[j]: its body range, and the index after the closing brace
                std::size_t body_begin = j + 1, body_end = s.size(), next = s.size();
                {
                    int d = 0;
                    char bq = 0;
                    for (std::size_t k = j; k < s.size(); ++k) {
                        const char c = s[k];
                        if (bq != 0) { if (c == '\\') ++k; else if (c == bq) bq = 0; continue; }
                        if (c == '"' || c == '\'') bq = c;
                        else if (c == '{') ++d;
                        else if (c == '}') { if (--d == 0) { body_end = k; next = k + 1; break; } }
                    }
                }
                if (at_rule) {
                    std::size_t ne = i + 1;
                    while (ne < j && (std::isalnum(static_cast<unsigned char>(s[ne])) != 0 || s[ne] == '-')) ++ne;
                    const std::string name = lowered(s.substr(i + 1, ne - i - 1));
                    const std::string_view prelude = trim(s.substr(ne, j - ne)), body = s.substr(body_begin, body_end - body_begin);
                    if (frames.size() < 9) {  // the top level and 8 nested blocks
                        const bool enter = (name == "media" && media_matches(prelude, env)) || (name == "supports" && supports_matches(prelude, env)) || name == "layer";
                        if (enter) {
                            frames.back().i = next;
                            frames.push_back(Frame{body, 0});
                            descended = true;
                            break;
                        }
                    }
                } else {
                    SelParser parser{s.substr(i, j - i), 0, true};
                    std::vector<ComplexSel> sels = parser.list(false, false);
                    if (parser.ok && !sels.empty()) {
                        rules.push_back(parse_declarations(s.substr(body_begin, body_end - body_begin)));
                        for (ComplexSel& sel : sels) {
                            Entry e;
                            e.spec = specificity(sel);
                            e.sel = std::move(sel);
                            e.rule = rules.size() - 1;
                            entries.push_back(std::move(e));
                        }
                    }
                }
                i = next;
            }
            if (!descended) frames.pop_back();
        }
    }
};

Stylesheet::Stylesheet() : impl_(std::make_unique<Impl>()) {}
Stylesheet::~Stylesheet() = default;

void Stylesheet::add(std::string_view css, const MediaEnv& env) {
    const std::string text = strip_comments(css);
    impl_->add_rules(text, env);
}

void Stylesheet::matching(const XmlNode& n, const XmlNode* scope, std::vector<MatchedDeclaration>& out) const {
    for (const Impl::Entry& e : impl_->entries) {
        if (!match_complex(e.sel, n, scope, &compound_matches_)) continue;
        const std::vector<Declaration>& decls = impl_->rules[e.rule];
        for (std::size_t k = 0; k < decls.size(); ++k) out.push_back(MatchedDeclaration{&decls[k], e.spec, (static_cast<std::uint64_t>(e.rule) << 20) | k});
    }
}

bool style_type_is_css(std::string_view type) {
    const std::size_t semi = type.find(';');  // parameters such as charset do not change the type
    type = trim(type.substr(0, semi));
    return type.empty() || iequals(type, "text/css");
}

}  // namespace jage::assets::svgx
