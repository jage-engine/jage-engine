#pragma once
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/speech.hpp"
#include "jage/core/json.hpp"
#include "jage/text/localization.hpp"

// Terms tooling (from SilentFuture's localisation library): usage scan, rename, CSV/TSV/XLSX export and import, validation.
namespace jage::ui {

struct TermUsage { std::string term, file; int line = 0; std::string kind; };  // kind: markup, scene, source, input, input-side
struct UsageReport { std::vector<TermUsage> usages; std::vector<std::string> unused, missing; };

// Scans *.uxml (loc=), scenes/**/*.json ("loc:term", "$term"), *.cpp *.hpp *.cs *.lua (Localize, JAGE_TERM, loc) and *.actions.json (the terms of maps, actions and scopes).
[[nodiscard]] UsageReport scan_usages(const text::LocalizationSource& source, std::span<const std::string> paths);
// Renames a term in the source and rewrites every reference in the scanned files; returns the files changed.
[[nodiscard]] std::vector<std::string> rename_term(text::LocalizationSource& source, std::string_view from, std::string_view to, std::span<const std::string> paths, std::string& error);

// Tables: Key, Type, Desc, a column per language; plural rows "#one", "#=0", "#ordinal:few", specialisations "@Touch".
[[nodiscard]] std::string export_table(const text::LocalizationSource& source, char separator);  // ',' CSV or '\t' TSV
struct ImportDiff { std::vector<std::string> added, changed, removed; std::size_t cells = 0; };
[[nodiscard]] bool import_table(text::LocalizationSource& source, std::string_view table, char separator, ImportDiff& diff, std::string& error, bool apply = true);
[[nodiscard]] std::vector<std::uint8_t> export_xlsx(const text::LocalizationSource& source);  // one worksheet per category
[[nodiscard]] bool import_xlsx(text::LocalizationSource& source, std::span<const std::uint8_t> bytes, ImportDiff& diff, std::string& error, bool apply = true);

struct ValidationIssue { std::string term, language, message; int severity = 1; };  // 1 warning, 2 error
[[nodiscard]] std::vector<ValidationIssue> validate_source(const text::LocalizationSource& source);

// The voices of a source (manual 12, "Voices"). A line is a text term marked as voiced or with a clip in any language.
struct VoiceIssue { std::string kind, term, language, clip; };  // no_clip, no_file, no_text, outdated, parameters, no_line: a file nobody names
struct VoiceCoverage { std::string language; std::size_t lines = 0, bound = 0, no_clip = 0, no_file = 0, no_text = 0, outdated = 0; };
struct VoiceReport { std::vector<VoiceCoverage> languages; std::vector<VoiceIssue> issues; };
inline constexpr std::string_view kVoicePattern = "voice/{language}/{term}";  // below assets/, without the file's ending; {name}: the term with _ for /
// Every enabled language, or the one named; without a single clip its lines are listed only when named. False for a pattern outside assets/.
[[nodiscard]] bool voice_report(const text::LocalizationSource& source, std::string_view project, VoiceReport& out, std::string& error, std::string_view language = {}, std::string_view pattern = kVoicePattern);
[[nodiscard]] core::json::Value voice_report_json(const VoiceReport& report);
// The clip of a line in a language with the text it has now, an asset id or a path below assets/; an empty clip takes the voice away.
[[nodiscard]] bool bind_voice(text::LocalizationSource& source, std::string_view project, std::string_view term, std::string_view language, std::string_view clip, std::string& error);
// Binds every file that follows the pattern to its line. A line that has a voice whose file exists keeps it, and the text it was recorded
// for; with `accept` a line that has the pattern's file takes today's text.
struct VoiceScan { struct Binding { std::string term, language, clip; }; std::vector<Binding> bound; std::size_t kept = 0; };
[[nodiscard]] bool scan_voices(text::LocalizationSource& source, std::string_view project, std::string_view pattern, bool accept, VoiceScan& out, std::string& error);
// The mouth shapes and cues of an entry's clip, as the game gets them.
[[nodiscard]] bool voice_track(const text::TermEntry& entry, std::string_view language, std::string_view project, assets::SpeechTrack& out, std::string& error);

// CSV helpers (RFC 4180 quoting)
[[nodiscard]] std::vector<std::vector<std::string>> parse_table(std::string_view text, char separator);
[[nodiscard]] std::string table_cell(std::string_view v, char separator);

}  // namespace jage::ui
