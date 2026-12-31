#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/text/parameters.hpp"
#include "jage/text/plural.hpp"

// Localisation runtime ported from SilentFuture's localisation library; files are source.json and <code>.json per language.
namespace jage::text {

enum class TermType : std::uint8_t { Text = 0, Font, Image, Audio, Prefab, Material, Mesh, Video, Child, Object };
[[nodiscard]] std::string_view term_type_name(TermType t) noexcept;
[[nodiscard]] bool parse_term_type(std::string_view name, TermType& out) noexcept;

enum class MissingPolicy : std::uint8_t { Fallback = 0, ShowTerm, Empty, ShowWarning };
enum class TranslationFlags : std::uint8_t { None = 0, AutoTranslated = 1, NeedsReview = 2 };

struct SpecializedValue { std::string name, value; std::vector<PluralForm> plurals, ordinals; };
// The recording of a line: a clip under the project's assets/ (its path or asset id) and the hash of the text it was spoken from.
struct TermVoice { std::string clip, text; };
[[nodiscard]] std::string voice_text_hash(std::string_view text);  // 16 hex digits
struct TermEntry {
    std::string key, value;
    std::vector<PluralForm> plurals, ordinals;
    std::vector<SpecializedValue> specializations;
    std::uint8_t flags = 0;
    TermVoice voice{};
    [[nodiscard]] bool has_content() const noexcept;
    [[nodiscard]] const SpecializedValue* specialization(std::string_view name) const noexcept JAGE_LIFETIMEBOUND;
};
struct TermDefinition {
    std::string key;
    TermType type = TermType::Text;
    std::string description, category;
    int max_length = 0;
    bool voiced = false;           // a line somebody speaks: every language wants a clip of it
    std::string speaker{};         // who says it: a term, or a name as it is
    [[nodiscard]] std::string category_or_prefix() const;  // explicit category, else the key's folder part
};
struct LanguageDefinition { std::string name, native_name, code; bool enabled = true; bool right_to_left = false; std::vector<std::string> fallbacks; };

class LanguageTable {
public:
    [[nodiscard]] const TermEntry* find(std::string_view key) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] TermEntry& entry(std::string_view key) JAGE_LIFETIMEBOUND;  // creates
    [[nodiscard]] bool remove(std::string_view key);
    [[nodiscard]] const std::map<std::string, TermEntry, std::less<>>& entries() const noexcept JAGE_LIFETIMEBOUND { return entries_; }
    [[nodiscard]] std::map<std::string, TermEntry, std::less<>>& entries() noexcept JAGE_LIFETIMEBOUND { return entries_; }
    [[nodiscard]] core::json::Value to_json() const;
    [[nodiscard]] bool from_json(const core::json::Value& v, std::string& error);
    void set_code(std::string_view c) { code_ = std::string(c); }
    [[nodiscard]] const std::string& code() const noexcept JAGE_LIFETIMEBOUND { return code_; }
private:
    std::string code_;
    std::map<std::string, TermEntry, std::less<>> entries_;
};

class LocalizationSource {
public:
    std::string name = "default";
    bool case_insensitive = false;
    MissingPolicy missing_policy = MissingPolicy::Fallback;
    std::string base_language;                          // the authoring language (placeholder reference)
    std::string folder;                                 // folder loaded from (source directory or mounted pack path)
    std::vector<TermDefinition> terms;
    std::vector<LanguageDefinition> languages;
    std::map<std::string, LanguageTable, std::less<>> tables;  // by code
    [[nodiscard]] const TermDefinition* term(std::string_view key) const noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] TermDefinition& define(std::string_view key, TermType type = TermType::Text) JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool remove_term(std::string_view key);        // definition and every entry
    [[nodiscard]] bool rename_term(std::string_view from, std::string_view to);
    [[nodiscard]] const LanguageDefinition* language(std::string_view code) const noexcept JAGE_LIFETIMEBOUND;
    LanguageDefinition& add_language(std::string_view code, std::string_view name = {}) JAGE_LIFETIMEBOUND;
    [[nodiscard]] LanguageTable* table(std::string_view code) noexcept JAGE_LIFETIMEBOUND;
    [[nodiscard]] const LanguageTable* table(std::string_view code) const noexcept JAGE_LIFETIMEBOUND;
    // Files: <folder>/source.json plus <folder>/<code>.json per language; saving is byte-stable.
    [[nodiscard]] bool load(std::string_view folder, std::string& error);
    [[nodiscard]] bool save(std::string_view folder, std::string& error) const;
    // Loads one language table (<folder>/<code>.json or an explicit file path) without modifying any source.
    [[nodiscard]] static bool load_table(std::string_view folder, std::string_view code, LanguageTable& out, std::string& error);
    [[nodiscard]] static bool load_table_file(std::string_view file_path, std::string_view expected_code, LanguageTable& out, std::string& error);
    // Atomically replaces one language table in place, preserving definitions, fallbacks and all other languages.
    [[nodiscard]] bool replace_table(std::string_view code, LanguageTable table);
    [[nodiscard]] core::json::Value to_json() const;
    [[nodiscard]] bool from_json(const core::json::Value& v, std::string& error);
};

// A line as the player hears it: its clip, the text and language it is spoken in, and the text and language the player reads.
struct VoicedLine { std::string term, clip, spoken, spoken_language, shown, shown_language, speaker; };

// One candidate asset reference of a localised asset term along the source priority and language fallback order.
struct LocalizedAssetCandidate {
    std::string value;
    std::string language;
    TermType declared_type = TermType::Text;
    bool has_definition = false;
    bool fallback = false;
};

struct LookupOptions {
    const Parameters* parameters = nullptr;
    bool has_count = false; PluralOperands count;  // explicit plural count (any number)
    bool ordinal = false;
    std::string_view specialization;              // overrides the resolver
    bool not_found_as_empty = false;
};

enum class TableLoadStatus : std::uint8_t { Invalid = 0, Pending = 1, Ready = 2, Failed = 3, Cancelled = 4 };
struct TableLoadResult {
    std::uint64_t id = 0;
    TableLoadStatus status = TableLoadStatus::Invalid;
    std::string language;
    std::string error;
    bool applied = false;
};

class LocalizationManager {
public:
    LocalizationManager();
    ~LocalizationManager();
    LocalizationManager(LocalizationManager&& other) noexcept;
    LocalizationManager& operator=(LocalizationManager&& other) noexcept;
    LocalizationManager(const LocalizationManager&) = delete;
    LocalizationManager& operator=(const LocalizationManager&) = delete;

    void add_source(std::shared_ptr<LocalizationSource> source, int priority = 0);  // higher priority wins
    void clear_sources();
    [[nodiscard]] const std::vector<std::shared_ptr<LocalizationSource>>& sources() const noexcept JAGE_LIFETIMEBOUND { return sources_; }
    [[nodiscard]] std::string_view current_language() const noexcept JAGE_LIFETIMEBOUND { return language_; }
    // Sets the current language (normalised); unknown codes fall back to the closest enabled language; fires change events.
    bool set_language(std::string_view code);
    // Picks the language: the persisted choice, else the device language detector, else the first enabled language.
    void select_initial_language();
    std::function<std::string()> device_language;         // e.g. the Steam language, else the OS locale
    std::function<std::string()> load_preference;         // persisted player choice
    std::function<void(std::string_view)> save_preference;
    std::function<std::string()> specialization_resolver; // "Touch", "Controller", "Console", "PC", "VR", platform names
    std::vector<const Parameters*> global_parameters;
    bool plural_marker_priority = false;
    [[nodiscard]] std::vector<std::string> languages() const;       // enabled codes across sources
    [[nodiscard]] std::vector<std::string> language_names() const;
    [[nodiscard]] bool has_term(std::string_view key) const;
    // The line's clip in the current language, else along the text's fallbacks; false when no language has one.
    [[nodiscard]] bool voice(std::string_view key, VoicedLine& out) const;
    // Asset reference candidates for `key` in source priority and language fallback order; false when none exist.
    [[nodiscard]] bool asset_candidates(std::string_view key, std::vector<LocalizedAssetCandidate>& out, std::string_view specialization = {}) const;
    [[nodiscard]] bool localize_asset(std::string_view key, LocalizedAssetCandidate& out, std::string_view specialization = {}) const;
    [[nodiscard]] std::string localize(std::string_view key, const LookupOptions& options = {}) const;
    [[nodiscard]] std::string localize(std::string_view key, const Parameters& parameters) const { LookupOptions o; o.parameters = &parameters; return localize(key, o); }
    [[nodiscard]] std::string localize_plural(std::string_view key, std::int64_t count, const Parameters* parameters = nullptr) const;
    [[nodiscard]] std::string localize_ordinal(std::string_view key, std::int64_t count, const Parameters* parameters = nullptr) const;
    // The parameter names the term's texts in the current language reference (value, plural, ordinal and specialised forms), in order.
    [[nodiscard]] std::vector<std::string> parameter_names(std::string_view key) const;
    [[nodiscard]] bool is_right_to_left() const;
    // Change events: called after every language switch or source change; returns an id for remove.
    std::uint64_t on_changed(std::function<void()> fn);
    void remove_changed(std::uint64_t id);
    void notify();
    [[nodiscard]] std::uint64_t version() const noexcept { return version_; }
    // Off-frame single-language table loading: reads and parses off the frame thread, swaps atomically on poll_table_loads().
    [[nodiscard]] static std::uint64_t next_table_load_id() noexcept;
    [[nodiscard]] std::uint64_t load_language_table_async(std::string_view code, std::shared_ptr<LocalizationSource> source = nullptr, std::string_view path = {}, std::string* error_out = nullptr);
    [[nodiscard]] std::uint64_t load_language_table_async(std::string_view code, std::shared_ptr<LocalizationSource> source, std::function<bool(LanguageTable&, std::string&)> loader, std::string* error_out = nullptr);
    bool cancel_table_load(std::uint64_t request_id);
    void cancel_all_table_loads();
    // Cancels unsettled loads with `reason`, clears slots, and returns every slot's terminal result for callers still holding ids.
    [[nodiscard]] std::vector<TableLoadResult> drain_cancelled_table_loads(std::string_view reason);
    std::size_t poll_table_loads();
    [[nodiscard]] TableLoadResult table_load_status(std::uint64_t request_id) const;
    void forget_table_load(std::uint64_t request_id);
    bool wait_table_load(std::uint64_t request_id, TableLoadResult& out);

private:
    struct TableLoadState;
    struct Found { const TermEntry* entry; const LocalizationSource* source; std::string language; };
    [[nodiscard]] bool find(std::string_view key, std::string_view language, Found& out, bool allow_fallback, bool with_voice = false) const;
    [[nodiscard]] std::string resolve_text(const Found& f, std::string_view key, const LookupOptions& options) const;
    std::vector<std::shared_ptr<LocalizationSource>> sources_;
    std::vector<int> priorities_;
    std::string language_;
    std::vector<std::pair<std::uint64_t, std::function<void()>>> listeners_;
    std::uint64_t next_listener_ = 1, version_ = 1;
    std::unique_ptr<TableLoadState> table_loads_;
};

}  // namespace jage::text
