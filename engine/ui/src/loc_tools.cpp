#include "jage/ui/loc_tools.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <unordered_set>

#include "jage/assets/image.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/text/language.hpp"

namespace jage::ui {
namespace {
using text::LanguageTable;
using text::LocalizationSource;
using text::PluralForm;
using text::TermEntry;

bool ends_with(std::string_view s, std::string_view suffix) { return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0; }
int line_of(std::string_view text, std::size_t pos) { return 1 + static_cast<int>(std::count(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(pos), '\n')); }

void collect_files(std::string_view path, std::vector<std::string>& out) {
    if (platform::is_directory(path)) { std::vector<platform::FileInfo> entries; if (platform::list_directory(path, entries)) for (const platform::FileInfo& e : entries) collect_files(platform::join(path, e.name), out); }
    else out.emplace_back(path);
}

// quoted string literal after a call name: Name("term")
void scan_calls(std::string_view text, std::string_view file, std::string_view kind, std::vector<TermUsage>& out) {
    for (const char* call : {"Localize(", "JAGE_TERM(", "loc(", "LocalizedString(", "localize(", "VoiceOver.Say(", "VoiceOver.SayAt(", "audio::say("}) {
        std::size_t pos = 0;
        while ((pos = text.find(call, pos)) != std::string_view::npos) {
            std::size_t q = pos + std::strlen(call);
            while (q < text.size() && (text[q] == ' ' || text[q] == '\t')) ++q;
            if (q < text.size() && text[q] == '"') { const std::size_t end = text.find('"', q + 1); if (end != std::string_view::npos) out.push_back(TermUsage{std::string(text.substr(q + 1, end - q - 1)), std::string(file), line_of(text, pos), std::string(kind)}); }
            pos = q;
        }
    }
}

// the names an input asset shows a player: input.<map>, input.<map>.<action>, input.<map>.scope.<scope>, and an axis' sides when the game names them
void scan_actions(const std::string& text, const std::string& file, std::vector<TermUsage>& out) {
    namespace json = core::json;
    json::Value root;
    json::ParseError error;
    if (!json::parse(text, root, error) || root.type() != json::Type::Object) return;
    const json::Value* format = root.find("format");
    const json::Value* name = root.find("name");
    const json::Value* actions = root.find("actions");
    if (format == nullptr || format->type() != json::Type::String || format->as_string() != "jage-input-actions") return;
    if (name == nullptr || name->type() != json::Type::String || name->as_string().empty() || actions == nullptr || actions->type() != json::Type::Array) return;
    const std::string map = "input." + name->as_string();
    auto add = [&](const std::string& term, const std::string& word, const char* kind) {
        for (const TermUsage& u : out) if (u.term == term && u.file == file) return;
        const std::size_t at = text.find("\"" + word + "\"");
        out.push_back(TermUsage{term, file, at == std::string::npos ? 1 : line_of(text, at), kind});
    };
    add(map, name->as_string(), "input");
    for (const json::Value& action : actions->as_array()) {
        const json::Value* called = action.type() == json::Type::Object ? action.find("name") : nullptr;
        if (called == nullptr || called->type() != json::Type::String || called->as_string().empty()) continue;
        add(map + "." + called->as_string(), called->as_string(), "input");
        if (const json::Value* scopes = action.find("scopes"); scopes != nullptr && scopes->type() == json::Type::Array)
            for (const json::Value& scope : scopes->as_array())
                if (scope.type() == json::Type::String && !scope.as_string().empty()) add(map + ".scope." + scope.as_string(), scope.as_string(), "input");
        const json::Value* bindings = action.find("bindings");
        if (bindings == nullptr || bindings->type() != json::Type::Array) continue;
        for (const json::Value& binding : bindings->as_array()) {
            if (binding.type() != json::Type::Object || binding.find("negative") == nullptr) continue;
            add(map + "." + called->as_string() + ".negative", called->as_string(), "input-side");
            add(map + "." + called->as_string() + ".positive", called->as_string(), "input-side");
            break;
        }
    }
}

void scan_file(const std::string& file, std::vector<TermUsage>& out) {
    std::string text;
    if (!platform::read_text(file, text)) return;
    if (ends_with(file, ".xml") || ends_with(file, ".uxml")) {
        for (const std::string_view prefix : {"loc=\"", "loc-font=\"", "loc-sprite=\"", "loc-audio=\"", "loc-video=\""}) {
            std::size_t pos = 0;
            while ((pos = text.find(prefix, pos)) != std::string_view::npos) {
                const std::size_t start = pos + prefix.size();
                const std::size_t end = text.find('"', start);
                if (end == std::string::npos) break;
                out.push_back(TermUsage{text.substr(start, end - start), file, line_of(text, pos), "markup"});
                pos = end;
            }
        }
    } else if (ends_with(file, ".json")) {
        if (ends_with(file, ".actions.json")) scan_actions(text, file, out);
        // "loc:term" string values and "$term" references inside scene objects
        std::size_t pos = 0;
        while ((pos = text.find("\"loc:", pos)) != std::string::npos) { const std::size_t end = text.find('"', pos + 5); if (end == std::string::npos) break; out.push_back(TermUsage{text.substr(pos + 5, end - pos - 5), file, line_of(text, pos), "scene"}); pos = end; }
        pos = 0;
        while ((pos = text.find("\"$", pos)) != std::string::npos) { const std::size_t end = text.find('"', pos + 2); if (end == std::string::npos) break; out.push_back(TermUsage{text.substr(pos + 2, end - pos - 2), file, line_of(text, pos), "scene"}); pos = end; }
    } else if (ends_with(file, ".cpp") || ends_with(file, ".hpp") || ends_with(file, ".cs") || ends_with(file, ".lua") || ends_with(file, ".slang")) {
        scan_calls(text, file, "source", out);
    }
}
}  // namespace

std::vector<std::vector<std::string>> parse_table(std::string_view text, char sep) {
    std::vector<std::vector<std::string>> rows;
    std::vector<std::string> row;
    std::string cell;
    bool quoted = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (quoted) {
            if (c == '"') { if (i + 1 < text.size() && text[i + 1] == '"') { cell.push_back('"'); ++i; } else quoted = false; }
            else cell.push_back(c);
        } else if (c == '"' && cell.empty()) quoted = true;
        else if (c == sep) { row.push_back(cell); cell.clear(); }
        else if (c == '\n' || c == '\r') { if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i; row.push_back(cell); cell.clear(); rows.push_back(row); row.clear(); }
        else cell.push_back(c);
    }
    if (!cell.empty() || !row.empty()) { row.push_back(cell); rows.push_back(row); }
    return rows;
}

std::string table_cell(std::string_view v, char sep) {
    const bool needs = v.find(sep) != std::string_view::npos || v.find('"') != std::string_view::npos || v.find('\n') != std::string_view::npos || v.find('\r') != std::string_view::npos || (!v.empty() && (v.front() == ' ' || v.back() == ' '));
    if (!needs) return std::string(v);
    std::string out = "\"";
    for (const char c : v) { if (c == '"') out += "\"\""; else out.push_back(c); }
    return out + "\"";
}

UsageReport scan_usages(const LocalizationSource& source, std::span<const std::string> paths) {
    UsageReport r;
    std::vector<std::string> files;
    for (const std::string& p : paths) collect_files(p, files);
    std::sort(files.begin(), files.end());
    for (const std::string& f : files) scan_file(f, r.usages);
    for (const text::TermDefinition& t : source.terms) if (!t.speaker.empty() && source.term(t.speaker) != nullptr) r.usages.push_back(TermUsage{t.speaker, "source.json", 0, "speaker"});
    std::vector<std::string> used;
    // an axis' sides are named by choice: without a term the page writes the action's name with - and +
    for (const TermUsage& u : r.usages) { if (std::find(used.begin(), used.end(), u.term) == used.end()) used.push_back(u.term); if (u.kind != "input-side" && source.term(u.term) == nullptr && std::find(r.missing.begin(), r.missing.end(), u.term) == r.missing.end()) r.missing.push_back(u.term); }
    for (const text::TermDefinition& t : source.terms) if (std::find(used.begin(), used.end(), t.key) == used.end()) r.unused.push_back(t.key);
    return r;
}

std::vector<std::string> rename_term(LocalizationSource& source, std::string_view from, std::string_view to, std::span<const std::string> paths, std::string& error) {
    std::vector<std::string> changed;
    if (!source.rename_term(from, to)) { error = "cannot rename " + std::string(from) + " to " + std::string(to) + " (missing or taken)"; return changed; }
    const UsageReport before = scan_usages(source, paths);
    std::vector<std::string> files;
    for (const TermUsage& u : before.usages) if (u.term == to && std::find(files.begin(), files.end(), u.file) == files.end()) files.push_back(u.file);
    // rename_term already moved the definition, so usages of `from` now report as missing: rewrite those files
    files.clear();
    for (const TermUsage& u : before.usages) if (u.term == from && std::find(files.begin(), files.end(), u.file) == files.end()) files.push_back(u.file);
    for (const std::string& f : files) {
        std::string text;
        if (!platform::read_text(f, text)) continue;
        const std::string patterns[] = {
            "loc=\"" + std::string(from) + "\"",
            "loc-font=\"" + std::string(from) + "\"",
            "loc-sprite=\"" + std::string(from) + "\"",
            "loc-audio=\"" + std::string(from) + "\"",
            "loc-video=\"" + std::string(from) + "\"",
            "\"loc:" + std::string(from) + "\"",
            "\"$" + std::string(from) + "\"",
            "(\"" + std::string(from) + "\""
        };
        const std::string replacements[] = {
            "loc=\"" + std::string(to) + "\"",
            "loc-font=\"" + std::string(to) + "\"",
            "loc-sprite=\"" + std::string(to) + "\"",
            "loc-audio=\"" + std::string(to) + "\"",
            "loc-video=\"" + std::string(to) + "\"",
            "\"loc:" + std::string(to) + "\"",
            "\"$" + std::string(to) + "\"",
            "(\"" + std::string(to) + "\""
        };
        bool any = false;
        for (int i = 0; i < 8; ++i) { std::size_t pos = 0; while ((pos = text.find(patterns[i], pos)) != std::string::npos) { text.replace(pos, patterns[i].size(), replacements[i]); pos += replacements[i].size(); any = true; } }
        if (any && platform::write_text(f, text)) changed.push_back(f);
    }
    return changed;
}

namespace {
struct Row { std::string key, type, desc; std::vector<std::string> values; };
std::vector<Row> rows_of(const LocalizationSource& source, const std::vector<std::string>& langs) {
    std::vector<Row> rows;
    for (const text::TermDefinition& t : source.terms) {
        auto cell = [&](const std::string& lang, auto pick) -> std::string { const LanguageTable* tb = source.table(lang); if (tb == nullptr) return {}; const TermEntry* e = tb->find(t.key); return e == nullptr ? std::string() : pick(*e); };
        Row main{t.key, std::string(text::term_type_name(t.type)), t.description, {}};
        for (const std::string& l : langs) main.values.push_back(cell(l, [](const TermEntry& e) { return e.value; }));
        rows.push_back(main);
        // plural and ordinal forms and specialisations: every key seen in any language
        std::vector<std::string> suffixes;
        for (const std::string& l : langs) { const LanguageTable* tb = source.table(l); const TermEntry* e = tb != nullptr ? tb->find(t.key) : nullptr; if (e == nullptr) continue; for (const PluralForm& f : e->plurals) suffixes.push_back("#" + f.key); for (const PluralForm& f : e->ordinals) suffixes.push_back("#ordinal:" + f.key); for (const text::SpecializedValue& s : e->specializations) { suffixes.push_back("@" + s.name); for (const PluralForm& f : s.plurals) suffixes.push_back("@" + s.name + "#" + f.key); } }
        std::sort(suffixes.begin(), suffixes.end());
        suffixes.erase(std::unique(suffixes.begin(), suffixes.end()), suffixes.end());
        for (const std::string& sfx : suffixes) {
            Row r{t.key + sfx, "", "", {}};
            for (const std::string& l : langs) r.values.push_back(cell(l, [&](const TermEntry& e) -> std::string {
                if (sfx[0] == '#') { const bool ord = sfx.starts_with("#ordinal:"); const std::string k = ord ? sfx.substr(9) : sfx.substr(1); for (const PluralForm& f : ord ? e.ordinals : e.plurals) if (f.key == k) return f.text; return {}; }
                const std::size_t hash = sfx.find('#');
                const std::string sname = sfx.substr(1, hash == std::string::npos ? std::string::npos : hash - 1);
                const text::SpecializedValue* s = e.specialization(sname);
                if (s == nullptr) return {};
                if (hash == std::string::npos) return s->value;
                for (const PluralForm& f : s->plurals) if (f.key == sfx.substr(hash + 1)) return f.text;
                return {};
            }));
            rows.push_back(r);
        }
    }
    return rows;
}
std::vector<std::string> language_codes(const LocalizationSource& source) { std::vector<std::string> l; for (const text::LanguageDefinition& d : source.languages) l.push_back(d.code); return l; }

void set_cell(LocalizationSource& source, const std::string& full_key, const std::string& lang, const std::string& value, const std::string& type, const std::string& desc) {
    std::string key = full_key, suffix;
    const std::size_t at = full_key.find_first_of("#@");
    if (at != std::string::npos) { key = full_key.substr(0, at); suffix = full_key.substr(at); }
    if (source.term(key) == nullptr) { text::TermType tt = text::TermType::Text; (void)text::parse_term_type(type, tt); text::TermDefinition& d = source.define(key, tt); d.description = desc; }
    else if (suffix.empty() && !type.empty()) { text::TermType tt; if (text::parse_term_type(type, tt)) const_cast<text::TermDefinition*>(source.term(key))->type = tt; if (!desc.empty()) const_cast<text::TermDefinition*>(source.term(key))->description = desc; }
    if (lang.empty()) return;
    if (source.language(lang) == nullptr) (void)source.add_language(lang);
    LanguageTable* tb = source.table(lang);
    if (tb == nullptr) return;
    if (value.empty() && tb->find(key) == nullptr) return;
    TermEntry& e = tb->entry(key);
    auto set_form = [&](std::vector<PluralForm>& forms, const std::string& k) { for (PluralForm& f : forms) if (f.key == k) { f.text = value; return; } forms.push_back(PluralForm{k, value}); };
    if (suffix.empty()) e.value = value;
    else if (suffix[0] == '#') { if (suffix.starts_with("#ordinal:")) set_form(e.ordinals, suffix.substr(9)); else set_form(e.plurals, suffix.substr(1)); }
    else {
        const std::size_t hash = suffix.find('#');
        const std::string sname = suffix.substr(1, hash == std::string::npos ? std::string::npos : hash - 1);
        text::SpecializedValue* s = nullptr;
        for (text::SpecializedValue& sv : e.specializations) if (text::language_equal_ascii(sv.name, sname)) s = &sv;
        if (s == nullptr) { e.specializations.push_back(text::SpecializedValue{sname, "", {}, {}}); s = &e.specializations.back(); }
        if (hash == std::string::npos) s->value = value; else set_form(s->plurals, suffix.substr(hash + 1));
    }
}

std::string cell_of(const LocalizationSource& source, std::string_view full_key, std::string_view lang) {
    const LanguageTable* tb = source.table(lang);
    if (tb == nullptr) return {};
    std::string_view key = full_key, suffix;
    if (const std::size_t at = full_key.find_first_of("#@"); at != std::string_view::npos) { key = full_key.substr(0, at); suffix = full_key.substr(at); }
    const TermEntry* e = tb->find(key);
    if (e == nullptr) return {};
    if (suffix.empty()) return e->value;
    if (suffix[0] == '#') {
        const bool ord = suffix.starts_with("#ordinal:");
        const std::string_view k = ord ? suffix.substr(9) : suffix.substr(1);
        for (const PluralForm& f : ord ? e->ordinals : e->plurals) if (f.key == k) return f.text;
        return {};
    }
    const std::size_t hash = suffix.find('#');
    const std::string_view sname = suffix.substr(1, hash == std::string_view::npos ? std::string_view::npos : hash - 1);
    const text::SpecializedValue* s = e->specialization(sname);
    if (s == nullptr) return {};
    if (hash == std::string_view::npos) return s->value;
    const std::string_view pk = suffix.substr(hash + 1);
    for (const PluralForm& f : s->plurals) if (f.key == pk) return f.text;
    return {};
}

bool import_rows(LocalizationSource& source, const std::vector<std::vector<std::string>>& rows, ImportDiff& diff, std::string& error, bool apply) {
    if (rows.empty() || rows[0].size() < 3 || rows[0][0] != "Key" || rows[0][1] != "Type" || rows[0][2] != "Desc") { error = "table must start with Key, Type, Desc, languages..."; return false; }
    struct LangCol { std::size_t col; std::string code; };
    std::vector<LangCol> langs;
    for (std::size_t c = 3; c < rows[0].size(); ++c) if (!rows[0][c].empty()) langs.push_back(LangCol{c, rows[0][c]});
    LocalizationSource scratch = source;
    std::unordered_set<std::string> seen;
    std::unordered_set<std::string> added_set(diff.added.begin(), diff.added.end());
    std::unordered_set<std::string> changed_set(diff.changed.begin(), diff.changed.end());
    for (std::size_t r = 1; r < rows.size(); ++r) {
        const std::vector<std::string>& row = rows[r];
        if (row.empty() || row[0].empty()) continue;
        const std::string& full_key = row[0];
        const std::string type = row.size() > 1 ? row[1] : "", desc = row.size() > 2 ? row[2] : "";
        const std::string key = full_key.substr(0, full_key.find_first_of("#@"));
        const bool existed = source.term(key) != nullptr;
        if (!existed && added_set.insert(key).second) diff.added.push_back(key);
        seen.insert(key);
        for (const LangCol& lc : langs) {
            const std::string value = lc.col < row.size() ? row[lc.col] : std::string();
            const std::string before = existed ? cell_of(source, full_key, lc.code) : std::string();
            if (before != value) {
                ++diff.cells;
                if (existed) {
                    const std::string tag = key + " [" + lc.code + "]";
                    if (changed_set.insert(tag).second) diff.changed.push_back(tag);
                }
            }
            set_cell(scratch, full_key, lc.code, value, type, desc);
        }
        if (langs.empty()) set_cell(scratch, full_key, "", "", type, desc);
    }
    for (const text::TermDefinition& t : source.terms) if (!seen.contains(t.key)) diff.removed.push_back(t.key);
    if (apply) source = std::move(scratch);
    return true;
}

// ---- xlsx: a stored zip with [Content_Types].xml, _rels, workbook, sheets with inline strings ----
std::uint32_t crc32(std::span<const std::uint8_t> data) {
    static constexpr auto table = [] {
        std::array<std::uint32_t, 256> entries{};
        for (std::uint32_t i = 0; i < entries.size(); ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            entries[i] = c;
        }
        return entries;
    }();
    std::uint32_t crc = 0xFFFFFFFFu;
    for (const std::uint8_t b : data) crc = table[(crc ^ b) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}
void put16(std::vector<std::uint8_t>& o, std::uint32_t v) { o.push_back(v & 255); o.push_back((v >> 8) & 255); }
void put32(std::vector<std::uint8_t>& o, std::uint32_t v) { put16(o, v & 0xFFFF); put16(o, v >> 16); }
struct ZipEntry { std::string name; std::string data; };
std::vector<std::uint8_t> zip_store(const std::vector<ZipEntry>& entries) {
    std::vector<std::uint8_t> out, central;
    for (const ZipEntry& e : entries) {
        const std::uint32_t offset = static_cast<std::uint32_t>(out.size());
        const std::uint32_t crc = crc32(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(e.data.data()), e.data.size()));
        put32(out, 0x04034b50); put16(out, 20); put16(out, 0); put16(out, 0); put16(out, 0); put16(out, 0); put32(out, crc); put32(out, static_cast<std::uint32_t>(e.data.size())); put32(out, static_cast<std::uint32_t>(e.data.size())); put16(out, static_cast<std::uint32_t>(e.name.size())); put16(out, 0);
        out.insert(out.end(), e.name.begin(), e.name.end());
        out.insert(out.end(), e.data.begin(), e.data.end());
        put32(central, 0x02014b50); put16(central, 20); put16(central, 20); put16(central, 0); put16(central, 0); put16(central, 0); put16(central, 0); put32(central, crc); put32(central, static_cast<std::uint32_t>(e.data.size())); put32(central, static_cast<std::uint32_t>(e.data.size())); put16(central, static_cast<std::uint32_t>(e.name.size())); put16(central, 0); put16(central, 0); put16(central, 0); put16(central, 0); put32(central, 0); put32(central, offset);
        central.insert(central.end(), e.name.begin(), e.name.end());
    }
    const std::uint32_t central_offset = static_cast<std::uint32_t>(out.size());
    out.insert(out.end(), central.begin(), central.end());
    put32(out, 0x06054b50); put16(out, 0); put16(out, 0); put16(out, static_cast<std::uint32_t>(entries.size())); put16(out, static_cast<std::uint32_t>(entries.size())); put32(out, static_cast<std::uint32_t>(central.size())); put32(out, central_offset); put16(out, 0);
    return out;
}
std::uint32_t get16(std::span<const std::uint8_t> d, std::size_t at) { return static_cast<std::uint32_t>(d[at]) | (static_cast<std::uint32_t>(d[at + 1]) << 8); }
std::uint32_t get32(std::span<const std::uint8_t> d, std::size_t at) { return get16(d, at) | (get16(d, at + 2) << 16); }
constexpr std::size_t kMaxXlsxColumns = 16384;
constexpr std::size_t kMaxZipTotalBytes = 64u * 1024u * 1024u;

bool parse_xlsx_column(std::string_view ref, std::size_t& col) noexcept {
    std::size_t v = 0, letters = 0;
    for (const char ch : ref) {
        if (ch < 'A' || ch > 'Z') break;
        if (v > kMaxXlsxColumns / 26 + 1) return false;
        v = v * 26 + static_cast<std::size_t>(ch - 'A' + 1);
        if (v > kMaxXlsxColumns) return false;
        ++letters;
    }
    if (letters == 0) return false;
    col = v - 1;
    return true;
}

bool parse_index(std::string_view s, std::size_t& out) noexcept {
    if (s.empty()) return false;
    std::size_t v = 0;
    for (const char ch : s) {
        if (ch < '0' || ch > '9') return false;
        if (v > (SIZE_MAX - 9) / 10) return false;
        v = v * 10 + static_cast<std::size_t>(ch - '0');
    }
    out = v;
    return true;
}

bool zip_read(std::span<const std::uint8_t> bytes, std::map<std::string, std::string>& files, std::string& error) {
    if (bytes.size() < 22) { error = "not a zip"; return false; }
    std::size_t eocd = bytes.size() - 22;
    while (eocd > 0 && get32(bytes, eocd) != 0x06054b50) --eocd;
    if (get32(bytes, eocd) != 0x06054b50) { error = "zip: no end record"; return false; }
    const std::uint32_t count = get16(bytes, eocd + 10);
    std::size_t pos = get32(bytes, eocd + 16), total = 0;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (pos > bytes.size() || bytes.size() - pos < 46 || get32(bytes, pos) != 0x02014b50) { error = "zip: bad central directory"; return false; }
        const std::uint32_t method = get16(bytes, pos + 10), csize = get32(bytes, pos + 20), usize = get32(bytes, pos + 24), nlen = get16(bytes, pos + 28), xlen = get16(bytes, pos + 30), clen = get16(bytes, pos + 32);
        const std::size_t offset = get32(bytes, pos + 42);
        if (bytes.size() - pos - 46 < nlen) { error = "zip: bad central directory"; return false; }
        const std::string name(reinterpret_cast<const char*>(bytes.data() + pos + 46), nlen);
        pos += std::size_t{46} + nlen + xlen + clen;
        if (offset > bytes.size() || bytes.size() - offset < 30 || get32(bytes, offset) != 0x04034b50) { error = "zip: bad local header"; return false; }
        const std::size_t data = offset + 30 + get16(bytes, offset + 26) + get16(bytes, offset + 28);
        if (data > bytes.size() || bytes.size() - data < csize) { error = "zip: truncated"; return false; }
        if (method == 0) {
            if (csize > kMaxZipTotalBytes - total) { error = "zip: " + name + ": uncompressed size over limit"; return false; }
            files[name] = std::string(reinterpret_cast<const char*>(bytes.data() + data), csize);
            total += csize;
        } else if (method == 8) {
            std::vector<std::uint8_t> raw;
            std::string ierr;
            const std::size_t limit = std::min<std::size_t>(usize, kMaxZipTotalBytes - total);
            if (!assets::inflate(bytes.subspan(data, csize), raw, ierr, limit)) { error = "zip: " + name + ": " + ierr; return false; }
            if (raw.size() != usize) { error = "zip: " + name + ": inflates to " + std::to_string(raw.size()) + " bytes, its header says " + std::to_string(usize); return false; }
            files[name].assign(raw.begin(), raw.end());
            total += raw.size();
        } else { error = "zip: unsupported method"; return false; }
    }
    return true;
}
std::string xml_escape(std::string_view s) { std::string o; for (const char c : s) { if (c == '&') o += "&amp;"; else if (c == '<') o += "&lt;"; else if (c == '>') o += "&gt;"; else if (c == '"') o += "&quot;"; else o.push_back(c); } return o; }
std::string xml_unescape(std::string_view s) {
    std::string o;
    o.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') { o.push_back(s[i]); continue; }
        const std::size_t semi = s.find(';', i);
        if (semi == std::string_view::npos) { o.push_back(s[i]); continue; }
        const std::string_view e = s.substr(i + 1, semi - i - 1);
        if (e == "amp") o.push_back('&');
        else if (e == "lt") o.push_back('<');
        else if (e == "gt") o.push_back('>');
        else if (e == "quot") o.push_back('"');
        else if (e == "apos") o.push_back('\'');
        else if (e.size() >= 2 && e[0] == '#') {
            const bool hex = e[1] == 'x' || e[1] == 'X';
            const std::string_view digits = hex ? e.substr(2) : e.substr(1);
            std::uint32_t cp = 0;
            bool ok = !digits.empty();
            for (const char ch : digits) {
                std::uint32_t d = 0;
                if (ch >= '0' && ch <= '9') d = static_cast<std::uint32_t>(ch - '0');
                else if (hex && ch >= 'a' && ch <= 'f') d = 10u + static_cast<std::uint32_t>(ch - 'a');
                else if (hex && ch >= 'A' && ch <= 'F') d = 10u + static_cast<std::uint32_t>(ch - 'A');
                else { ok = false; break; }
                cp = cp * (hex ? 16u : 10u) + d;
                if (cp > 0x10FFFFu) { ok = false; break; }
            }
            if (!ok || (cp >= 0xD800u && cp <= 0xDFFFu)) o.append(s.substr(i, semi - i + 1));
            else if (cp < 0x80u) o.push_back(static_cast<char>(cp));
            else if (cp < 0x800u) { o.push_back(static_cast<char>(0xC0u | (cp >> 6))); o.push_back(static_cast<char>(0x80u | (cp & 0x3Fu))); }
            else if (cp < 0x10000u) { o.push_back(static_cast<char>(0xE0u | (cp >> 12))); o.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu))); o.push_back(static_cast<char>(0x80u | (cp & 0x3Fu))); }
            else { o.push_back(static_cast<char>(0xF0u | (cp >> 18))); o.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu))); o.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu))); o.push_back(static_cast<char>(0x80u | (cp & 0x3Fu))); }
        } else o.append(s.substr(i, semi - i + 1));
        i = semi;
    }
    return o;
}
std::string column_name(std::size_t index) { std::string s; ++index; while (index > 0) { const std::size_t r = (index - 1) % 26; s.insert(s.begin(), static_cast<char>('A' + r)); index = (index - 1) / 26; } return s; }
std::string sheet_name(std::string s) { for (char& c : s) if (c == '/' || c == '\\' || c == '?' || c == '*' || c == '[' || c == ']' || c == ':') c = '-'; if (s.empty()) s = "Default"; if (s.size() > 31) s.resize(31); return s; }
}  // namespace

std::string export_table(const LocalizationSource& source, char sep) {
    const std::vector<std::string> langs = language_codes(source);
    std::string out = "Key" + std::string(1, sep) + "Type" + std::string(1, sep) + "Desc";
    for (const std::string& l : langs) out += std::string(1, sep) + table_cell(l, sep);
    out += "\n";
    for (const Row& r : rows_of(source, langs)) { out += table_cell(r.key, sep) + sep + table_cell(r.type, sep) + sep + table_cell(r.desc, sep); for (const std::string& v : r.values) out += std::string(1, sep) + table_cell(v, sep); out += "\n"; }
    return out;
}

bool import_table(LocalizationSource& source, std::string_view table, char sep, ImportDiff& diff, std::string& error, bool apply) { return import_rows(source, parse_table(table, sep), diff, error, apply); }

std::vector<std::uint8_t> export_xlsx(const LocalizationSource& source) {
    const std::vector<std::string> langs = language_codes(source);
    const std::vector<Row> rows = rows_of(source, langs);
    // worksheets by category (the key's folder), "Default" for the rest; keys stay full
    std::vector<std::string> categories;
    std::map<std::string, std::vector<const Row*>> by_cat;
    for (const Row& r : rows) { const std::string key = r.key.substr(0, r.key.find_first_of("#@")); const text::TermDefinition* d = source.term(key); std::string cat = d != nullptr ? d->category_or_prefix() : std::string(); if (cat.empty()) cat = "Default"; if (!by_cat.contains(cat)) categories.push_back(cat); by_cat[cat].push_back(&r); }
    std::vector<ZipEntry> entries;
    std::string types = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n<Types xmlns=\"http://schemas.openxmlformats.org/package/2006/content-types\"><Default Extension=\"rels\" ContentType=\"application/vnd.openxmlformats-package.relationships+xml\"/><Default Extension=\"xml\" ContentType=\"application/xml\"/><Override PartName=\"/xl/workbook.xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.sheet.main+xml\"/>";
    std::string workbook = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n<workbook xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\" xmlns:r=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships\"><sheets>";
    std::string wb_rels = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\">";
    for (std::size_t s = 0; s < categories.size(); ++s) {
        const std::string n = std::to_string(s + 1);
        types += "<Override PartName=\"/xl/worksheets/sheet" + n + ".xml\" ContentType=\"application/vnd.openxmlformats-officedocument.spreadsheetml.worksheet+xml\"/>";
        workbook += "<sheet name=\"" + xml_escape(sheet_name(categories[s])) + "\" sheetId=\"" + n + "\" r:id=\"rId" + n + "\"/>";
        wb_rels += "<Relationship Id=\"rId" + n + "\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/worksheet\" Target=\"worksheets/sheet" + n + ".xml\"/>";
        std::string sheet = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n<worksheet xmlns=\"http://schemas.openxmlformats.org/spreadsheetml/2006/main\"><sheetData>";
        auto row_xml = [&](std::size_t r, const std::vector<std::string>& cells) { std::string x = "<row r=\"" + std::to_string(r) + "\">"; for (std::size_t c = 0; c < cells.size(); ++c) { if (cells[c].empty()) continue; x += "<c r=\"" + column_name(c) + std::to_string(r) + "\" t=\"inlineStr\"><is><t xml:space=\"preserve\">" + xml_escape(cells[c]) + "</t></is></c>"; } return x + "</row>"; };
        std::vector<std::string> header = {"Key", "Type", "Desc"};
        for (const std::string& l : langs) header.push_back(l);
        sheet += row_xml(1, header);
        std::size_t rn = 2;
        for (const Row* r : by_cat[categories[s]]) { std::vector<std::string> cells = {r->key, r->type, r->desc}; for (const std::string& v : r->values) cells.push_back(v); sheet += row_xml(rn++, cells); }
        sheet += "</sheetData></worksheet>";
        entries.push_back(ZipEntry{"xl/worksheets/sheet" + n + ".xml", sheet});
    }
    types += "</Types>";
    workbook += "</sheets></workbook>";
    wb_rels += "</Relationships>";
    entries.insert(entries.begin(), ZipEntry{"[Content_Types].xml", types});
    entries.insert(entries.begin() + 1, ZipEntry{"_rels/.rels", "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n<Relationships xmlns=\"http://schemas.openxmlformats.org/package/2006/relationships\"><Relationship Id=\"rId1\" Type=\"http://schemas.openxmlformats.org/officeDocument/2006/relationships/officeDocument\" Target=\"xl/workbook.xml\"/></Relationships>"});
    entries.insert(entries.begin() + 2, ZipEntry{"xl/workbook.xml", workbook});
    entries.insert(entries.begin() + 3, ZipEntry{"xl/_rels/workbook.xml.rels", wb_rels});
    return zip_store(entries);
}

bool import_xlsx(LocalizationSource& source, std::span<const std::uint8_t> bytes, ImportDiff& diff, std::string& error, bool apply) {
    std::map<std::string, std::string> files;
    if (!zip_read(bytes, files, error)) return false;
    // shared strings (files written by other tools)
    std::vector<std::string> shared;
    if (const auto it = files.find("xl/sharedStrings.xml"); it != files.end()) {
        const std::string& ss = it->second;
        std::size_t pos = 0;
        while ((pos = ss.find("<si>", pos)) != std::string::npos) {
            const std::size_t end = ss.find("</si>", pos + 4);
            if (end == std::string::npos) break;
            std::string text;
            std::size_t t = pos + 4;
            while ((t = ss.find("<t", t)) != std::string::npos && t < end) {
                const std::size_t close = ss.find('>', t + 2);
                if (close == std::string::npos || close >= end) break;
                if (ss[close - 1] == '/') { t = close + 1; continue; }
                const std::size_t tend = ss.find("</t>", close + 1);
                if (tend == std::string::npos || tend > end) break;
                text += xml_unescape(std::string_view(ss.data() + close + 1, tend - close - 1));
                t = tend + 4;
            }
            shared.push_back(std::move(text));
            pos = end + 5;
        }
    }
    std::vector<std::vector<std::string>> all_rows;
    std::vector<std::string> sheet_files;
    for (const auto& [name, content] : files) if (name.starts_with("xl/worksheets/sheet") && ends_with(name, ".xml")) sheet_files.push_back(name);
    std::sort(sheet_files.begin(), sheet_files.end(), [](const std::string& a, const std::string& b) { return a.size() != b.size() ? a.size() < b.size() : a < b; });
    bool header_done = false;
    std::unordered_map<std::size_t, std::size_t> col_map;
    for (const std::string& sf : sheet_files) {
        const std::string& x = files[sf];
        std::size_t pos = 0;
        bool first = true;
        while ((pos = x.find("<row", pos)) != std::string::npos) {
            const std::size_t row_tag_end = x.find('>', pos + 4);
            if (row_tag_end == std::string::npos) break;
            if (x[row_tag_end - 1] == '/') { pos = row_tag_end + 1; continue; }
            const std::size_t end = x.find("</row>", row_tag_end + 1);
            if (end == std::string::npos) break;
            std::vector<std::pair<std::size_t, std::string>> cells;
            std::size_t c = row_tag_end + 1, next_col = 0;
            while ((c = x.find("<c", c)) != std::string::npos && c < end) {
                if (c + 2 >= end || (x[c + 2] != ' ' && x[c + 2] != '>' && x[c + 2] != '/')) { c += 2; continue; }
                const std::size_t tag_end = x.find('>', c + 2);
                if (tag_end == std::string::npos || tag_end >= end) break;
                const std::string_view tag(x.data() + c, tag_end - c);
                std::size_t col = next_col;
                if (const std::size_t rp = tag.find("r=\""); rp != std::string_view::npos) {
                    if (!parse_xlsx_column(tag.substr(rp + 3), col)) { error = "xlsx: column reference out of range"; return false; }
                } else if (col >= kMaxXlsxColumns) { error = "xlsx: column reference out of range"; return false; }
                next_col = col + 1;
                std::string value;
                if (tag.back() != '/') {
                    const std::size_t cell_end = x.find("</c>", tag_end + 1);
                    if (cell_end == std::string::npos || cell_end > end) break;
                    const std::string_view body(x.data() + tag_end + 1, cell_end - tag_end - 1);
                    const std::size_t v = body.find("<v>");
                    const std::size_t t = body.find("<t");
                    if (tag.find("t=\"s\"") != std::string_view::npos && v != std::string_view::npos) {
                        const std::size_t vend = body.find("</v>", v + 3);
                        std::size_t idx = 0;
                        if (vend != std::string_view::npos && parse_index(body.substr(v + 3, vend - v - 3), idx) && idx < shared.size()) value = shared[idx];
                    } else if (t != std::string_view::npos) {
                        const std::size_t close = body.find('>', t + 2);
                        if (close != std::string_view::npos && body[close - 1] != '/') {
                            const std::size_t tend = body.find("</t>", close + 1);
                            if (tend != std::string_view::npos) value = xml_unescape(body.substr(close + 1, tend - close - 1));
                        }
                    } else if (v != std::string_view::npos) {
                        const std::size_t vend = body.find("</v>", v + 3);
                        if (vend != std::string_view::npos) value = std::string(body.substr(v + 3, vend - v - 3));
                    }
                    c = cell_end + 4;
                } else c = tag_end + 1;
                cells.emplace_back(col, std::move(value));
            }
            if (first) {
                first = false;
                if (!header_done) {
                    // Compact sparse columns to Key, Type, Desc plus non-empty language headers in column order.
                    std::map<std::size_t, std::string> by_col;
                    for (auto& [col, val] : cells) by_col[col] = std::move(val);
                    std::vector<std::string> header;
                    if (!by_col.empty()) {
                        header.resize(3);
                        for (std::size_t k = 0; k < 3; ++k) {
                            col_map[k] = k;
                            if (auto it = by_col.find(k); it != by_col.end()) header[k] = std::move(it->second);
                        }
                        for (auto& [col, val] : by_col) {
                            if (col >= 3 && !val.empty()) { col_map[col] = header.size(); header.push_back(std::move(val)); }
                        }
                    }
                    all_rows.push_back(std::move(header));
                    header_done = true;
                }
            } else {
                std::vector<std::string> row;
                for (auto& [col, val] : cells) {
                    const auto it = col_map.find(col);
                    if (it == col_map.end()) continue;
                    if (row.size() <= it->second) row.resize(it->second + 1);
                    row[it->second] = std::move(val);
                }
                all_rows.push_back(std::move(row));
            }
            pos = end + 6;
        }
    }
    return import_rows(source, all_rows, diff, error, apply);
}

std::vector<ValidationIssue> validate_source(const LocalizationSource& source) {
    std::vector<ValidationIssue> out;
    const std::string base = source.base_language.empty() ? (source.languages.empty() ? std::string() : source.languages.front().code) : source.base_language;
    const LanguageTable* bt = base.empty() ? nullptr : source.table(base);
    for (const text::TermDefinition& t : source.terms) {
        if (t.type != text::TermType::Text) continue;
        const TermEntry* be = bt != nullptr ? bt->find(t.key) : nullptr;
        std::vector<std::string> base_names = be != nullptr ? text::parameter_referenced_names(be->value) : std::vector<std::string>{};
        std::sort(base_names.begin(), base_names.end());
        for (const text::LanguageDefinition& l : source.languages) {
            if (!l.enabled) continue;
            const LanguageTable* tb = source.table(l.code);
            const TermEntry* e = tb != nullptr ? tb->find(t.key) : nullptr;
            if (e == nullptr || !e->has_content()) { out.push_back(ValidationIssue{t.key, l.code, "missing translation", 1}); continue; }
            if (be != nullptr && e != be) { std::vector<std::string> names = text::parameter_referenced_names(e->value); std::sort(names.begin(), names.end()); if (names != base_names) out.push_back(ValidationIssue{t.key, l.code, "placeholders differ from " + base, 2}); }
            if (t.max_length > 0) { std::size_t len = 0; for (const char c : e->value) if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++len; if (len > static_cast<std::size_t>(t.max_length)) out.push_back(ValidationIssue{t.key, l.code, "longer than " + std::to_string(t.max_length), 1}); }
            if (!e->plurals.empty()) { for (const text::PluralCategory c : text::plural_categories(l.code)) { bool have = false; for (const PluralForm& f : e->plurals) if (f.key == text::plural_key(c)) have = true; if (!have && c != text::PluralCategory::Other) out.push_back(ValidationIssue{t.key, l.code, "plural form missing: " + std::string(text::plural_key(c)), 1}); } }
        }
    }
    return out;
}

}  // namespace jage::ui
