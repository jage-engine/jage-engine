#pragma once
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/content_hash.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/ui/style.hpp"

// Stylesheets in a CSS subset: cascade by specificity then source order, over the default sheet; inline `style` wins.
namespace jage::ui {

enum class Pseudo : std::uint8_t { Hover = 1, Active = 2, Focus = 4, Disabled = 8, Checked = 16, Root = 32, Enabled = 64, Selected = 128 };

struct SimpleSelector {
    std::string type;                  // "" matches any
    std::string name;                  // #name
    std::vector<std::string> classes;  // .a.b
    std::uint8_t pseudo = 0;           // Pseudo bits
    bool operator==(const SimpleSelector& o) const noexcept { return type == o.type && name == o.name && classes == o.classes && pseudo == o.pseudo; }
};
struct Selector {
    std::vector<SimpleSelector> parts;   // right to left is parts.back() first
    std::vector<bool> child_combinator;  // child_combinator[i]: parts[i] must be the parent of parts[i+1]
    [[nodiscard]] std::uint32_t specificity() const noexcept;  // ids << 16 | (classes + pseudos) << 8 | types
    [[nodiscard]] std::string text() const;
};
// Media queries match profile, platform, locale, direction, dimensions and safe area.
struct MediaFeature { std::string name; std::vector<std::string> values; };
struct MediaQuery { bool negated = false; std::vector<MediaFeature> features; };
struct MediaCondition { std::vector<MediaQuery> queries; std::string text; };

struct Insets {
    float top = 0, right = 0, bottom = 0, left = 0;
    bool operator==(const Insets&) const = default;
};
struct MediaContext {
    std::string profile, platform, locale;
    bool right_to_left = false;
    float width = 0, height = 0;
    Insets safe_area{};
    [[nodiscard]] std::string_view size_class() const noexcept { return width < 600 ? "compact" : width < 1200 ? "medium" : "expanded"; }
    bool operator==(const MediaContext&) const = default;
};
// The adapter's profile ("handheld", "console", else "desktop") and platform name.
[[nodiscard]] MediaContext platform_media_context();
[[nodiscard]] bool parse_media_condition(std::string_view text, MediaCondition& out, std::string& error);
[[nodiscard]] bool media_matches(const MediaCondition& condition, const MediaContext& context);

struct Rule {
    std::vector<Selector> selectors;
    std::vector<Declaration> declarations;
    std::vector<CompiledDeclaration> compiled;
    std::vector<std::string> compiled_strings;
    std::vector<std::vector<Transition>> compiled_transitions;
    CompiledExtras compiled_extras;
    std::uint32_t order = 0;  // source order across all sheets
    int media = -1;           // index into Stylesheet::media(), -1: always
    std::uint32_t last_transition = 0;  // one-based position in compiled, zero without a transition
    std::vector<std::pair<std::string, std::string>> variables;  // `--name: value` declared in this rule: in scope on the elements it matches
};
// A rule that matches an element, at the highest specificity among its matching selectors.
// push: the match's place in source order, the cascade sort's last key (manual 13, "Cascade order and the rule index").
struct StyleMatch { std::uint32_t specificity = 0; std::uint32_t order = 0; std::uint32_t sheet = 0; std::uint32_t push = 0; const Rule* rule = nullptr; };
struct MediaVariables { int media = -1; std::map<std::string, std::string> values; };  // `--name: value` declared inside an @media block
// `property`: the declaration's name in an issue of a kind Property or Value.
struct StyleIssue { int line = 0; std::string message; int column = 0; IssueKind kind = IssueKind::Syntax; std::string property = {}; };
// A selector as it stands in the sheet, for what reads the file and not the cascade: where each of its parts begins, as sheet_place takes it.
struct SheetSelector { Selector selector; std::vector<std::size_t> at; };

class Stylesheet {
public:
    // An extension sheet may only use editor tokens and applies below the given class.
    [[nodiscard]] bool parse(std::string_view source, std::vector<StyleIssue>& issues, std::string_view name = {}, std::vector<SheetSelector>* selectors = nullptr, std::string_view extension_scope = {});
    [[nodiscard]] const std::vector<Rule>& rules() const noexcept JAGE_LIFETIMEBOUND { return rules_; }
    [[nodiscard]] const std::vector<Rule>& scopes() const noexcept JAGE_LIFETIMEBOUND { return scopes_; }  // variables-only blocks: where their variables are in scope
    [[nodiscard]] const std::map<std::string, std::string>& variables() const noexcept JAGE_LIFETIMEBOUND { return variables_; }
    [[nodiscard]] const std::vector<MediaCondition>& media() const noexcept JAGE_LIFETIMEBOUND { return media_; }
    [[nodiscard]] const std::vector<MediaVariables>& media_variables() const noexcept JAGE_LIFETIMEBOUND { return media_variables_; }
    [[nodiscard]] std::string_view name() const noexcept JAGE_LIFETIMEBOUND { return name_; }
    [[nodiscard]] core::ContentHash content_hash() const noexcept { return content_hash_; }
    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] std::string text() const;  // normalised serialisation
    void clear() { rules_.clear(); scopes_.clear(); variables_.clear(); media_.clear(); media_variables_.clear(); content_hash_ = {}; valid_ = true; }
private:
    struct Reading;
    bool parse_block(Reading& reading, std::string_view source, int media, std::uint32_t base_order);
    std::vector<Rule> rules_;
    std::vector<Rule> scopes_;
    std::map<std::string, std::string> variables_;  // :root { --x: ... } and top-level variables
    std::vector<MediaCondition> media_;
    std::vector<MediaVariables> media_variables_;
    std::string name_;
    core::ContentHash content_hash_{};
    bool valid_ = true;
};

// The place in the sheet of the byte `at` of its text without comments.
[[nodiscard]] TextPlace sheet_place(std::string_view sheet, std::size_t at);
// `at` takes the offset of each part, after a failure the offset of the fault last.
[[nodiscard]] bool parse_selector(std::string_view text, Selector& out, std::string& error, std::vector<std::size_t>* at = nullptr);
// The declarations of "a: b; c: d" as views into `text`; one without a ':' has a `value` without data.
struct DeclarationText { std::string_view property, value; };
[[nodiscard]] std::vector<DeclarationText> declaration_texts(std::string_view text);
// Parses "a: b; c: d" into declarations (variables substituted from `variables`).
[[nodiscard]] std::vector<Declaration> parse_declarations(std::string_view text, const std::map<std::string, std::string>& variables, std::vector<StyleIssue>& issues, int line = 0);
[[nodiscard]] std::string substitute_variables(std::string_view value, const std::map<std::string, std::string>& variables);
// var() from the element's scope first, then from `fallback` (every sheet's variables)
[[nodiscard]] std::string substitute_variables(std::string_view value, const std::map<std::string, std::string, std::less<>>* scope, const std::map<std::string, std::string>& fallback);
void substitute_variables_into(std::string_view value, const std::map<std::string, std::string, std::less<>>* scope, const std::map<std::string, std::string, std::less<>>& fallback, std::string& out);

}  // namespace jage::ui
