#include "jage/text/localization.hpp"
#include "jage/core/file_format.hpp"
#include "jage/core/hash.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>

#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/text/language.hpp"

namespace jage::text {
namespace {
constexpr const char* kTypeNames[] = {"text", "font", "image", "audio", "prefab", "material", "mesh", "video", "child", "object"};
using core::json::Array;
using core::json::Object;
using core::json::Value;

Value forms_json(const std::vector<PluralForm>& forms) { Object o; for (const PluralForm& f : forms) o.emplace_back(f.key, Value(f.text)); return Value(std::move(o)); }
std::vector<PluralForm> forms_from(const Value* v) { std::vector<PluralForm> out; if (v == nullptr) return out; for (const auto& [k, t] : v->as_object()) out.push_back(PluralForm{k, t.as_string()}); return out; }
std::string get_string(const Value& v, const char* key) { const Value* f = v.find(key); return f != nullptr && f->type() == core::json::Type::String ? f->as_string() : std::string(); }
}  // namespace

std::string voice_text_hash(std::string_view text) {
    char hex[17];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(core::fnv1a64(text)));
    return hex;
}

std::string_view term_type_name(TermType t) noexcept { return kTypeNames[static_cast<int>(t)]; }
bool parse_term_type(std::string_view name, TermType& out) noexcept { for (int i = 0; i < 10; ++i) if (language_equal_ascii(kTypeNames[i], name)) { out = static_cast<TermType>(i); return true; } out = TermType::Text; return false; }

bool TermEntry::has_content() const noexcept {
    if (!value.empty()) return true;
    for (const PluralForm& f : plurals) if (!f.text.empty()) return true;
    for (const PluralForm& f : ordinals) if (!f.text.empty()) return true;
    return false;
}
const SpecializedValue* TermEntry::specialization(std::string_view name) const noexcept JAGE_LIFETIMEBOUND { for (const SpecializedValue& s : specializations) if (language_equal_ascii(s.name, name)) return &s; return nullptr; }

std::string TermDefinition::category_or_prefix() const {
    if (!category.empty()) return category;
    const std::size_t i = key.find_last_of("/\\");
    return i == std::string::npos ? std::string() : key.substr(0, i);
}

const TermEntry* LanguageTable::find(std::string_view key) const noexcept JAGE_LIFETIMEBOUND { const auto it = entries_.find(key); return it == entries_.end() ? nullptr : &it->second; }
TermEntry& LanguageTable::entry(std::string_view key) JAGE_LIFETIMEBOUND { auto it = entries_.find(key); if (it == entries_.end()) { TermEntry e; e.key = std::string(key); it = entries_.emplace(std::string(key), std::move(e)).first; } return it->second; }
bool LanguageTable::remove(std::string_view key) { const auto it = entries_.find(key); if (it == entries_.end()) return false; entries_.erase(it); return true; }

Value LanguageTable::to_json() const {
    Object root;
    root.emplace_back("format", Value("jage-language"));
    root.emplace_back("version", Value(1));
    root.emplace_back("code", Value(code_));
    Object terms;
    for (const auto& [key, e] : entries_) {
        Object o;
        o.emplace_back("value", Value(e.value));
        if (!e.plurals.empty()) o.emplace_back("plurals", forms_json(e.plurals));
        if (!e.ordinals.empty()) o.emplace_back("ordinals", forms_json(e.ordinals));
        if (!e.specializations.empty()) {
            Object sp;
            for (const SpecializedValue& s : e.specializations) { Object so; so.emplace_back("value", Value(s.value)); if (!s.plurals.empty()) so.emplace_back("plurals", forms_json(s.plurals)); if (!s.ordinals.empty()) so.emplace_back("ordinals", forms_json(s.ordinals)); sp.emplace_back(s.name, Value(std::move(so))); }
            o.emplace_back("specializations", Value(std::move(sp)));
        }
        if (e.flags != 0) { Array flags; if (e.flags & static_cast<std::uint8_t>(TranslationFlags::AutoTranslated)) flags.emplace_back("auto-translated"); if (e.flags & static_cast<std::uint8_t>(TranslationFlags::NeedsReview)) flags.emplace_back("needs-review"); o.emplace_back("flags", Value(std::move(flags))); }
        if (!e.voice.clip.empty()) {
            Object voice{{"clip", Value(e.voice.clip)}};
            if (!e.voice.text.empty()) voice.emplace_back("text", Value(e.voice.text));
            o.emplace_back("voice", Value(std::move(voice)));
        }
        terms.emplace_back(key, Value(std::move(o)));
    }
    root.emplace_back("terms", Value(std::move(terms)));
    return Value(std::move(root));
}

bool LanguageTable::from_json(const Value& v, std::string& error) {
    if (v.type() != core::json::Type::Object || get_string(v, "format") != "jage-language") { error = "not a jage-language file"; return false; }
    if (core::newer_format(v, "jage-language", error)) return false;
    code_ = get_string(v, "code");
    entries_.clear();
    const Value* terms = v.find("terms");
    if (terms == nullptr) return true;
    if (terms->type() != core::json::Type::Object) { error = "terms must be a JSON object"; return false; }
    for (const auto& [key, o] : terms->as_object()) {
        if (o.type() != core::json::Type::Object) { error = "term entry '" + key + "' must be a JSON object"; return false; }
        TermEntry e;
        e.key = key;
        e.value = get_string(o, "value");
        const Value* pl = o.find("plurals");
        if (pl != nullptr && pl->type() != core::json::Type::Object) { error = "plurals of '" + key + "' must be a JSON object"; return false; }
        e.plurals = forms_from(pl);
        const Value* ord = o.find("ordinals");
        if (ord != nullptr && ord->type() != core::json::Type::Object) { error = "ordinals of '" + key + "' must be a JSON object"; return false; }
        e.ordinals = forms_from(ord);
        if (const Value* sp = o.find("specializations")) {
            if (sp->type() != core::json::Type::Object) { error = "specializations of '" + key + "' must be a JSON object"; return false; }
            for (const auto& [name, so] : sp->as_object()) {
                if (so.type() != core::json::Type::Object) { error = "specialization '" + name + "' of '" + key + "' must be a JSON object"; return false; }
                SpecializedValue s;
                s.name = name;
                s.value = get_string(so, "value");
                s.plurals = forms_from(so.find("plurals"));
                s.ordinals = forms_from(so.find("ordinals"));
                e.specializations.push_back(std::move(s));
            }
        }
        if (const Value* flags = o.find("flags")) {
            if (flags->type() != core::json::Type::Array) { error = "flags of '" + key + "' must be a JSON array"; return false; }
            for (const Value& f : flags->as_array()) { if (f.as_string() == "auto-translated") e.flags |= static_cast<std::uint8_t>(TranslationFlags::AutoTranslated); if (f.as_string() == "needs-review") e.flags |= static_cast<std::uint8_t>(TranslationFlags::NeedsReview); }
        }
        if (const Value* voice = o.find("voice"); voice != nullptr && voice->type() == core::json::Type::Object) e.voice = {get_string(*voice, "clip"), get_string(*voice, "text")};
        entries_.emplace(key, std::move(e));
    }
    return true;
}

const TermDefinition* LocalizationSource::term(std::string_view key) const noexcept JAGE_LIFETIMEBOUND { for (const TermDefinition& t : terms) if (case_insensitive ? language_equal_ascii(t.key, key) : t.key == key) return &t; return nullptr; }
TermDefinition& LocalizationSource::define(std::string_view key, TermType type) JAGE_LIFETIMEBOUND {
    for (TermDefinition& t : terms) if (t.key == key) return t;
    TermDefinition d;
    d.key = std::string(key);
    d.type = type;
    terms.push_back(std::move(d));
    std::sort(terms.begin(), terms.end(), [](const TermDefinition& a, const TermDefinition& b) { return a.key < b.key; });
    for (TermDefinition& t : terms) if (t.key == key) return t;
    return terms.back();
}
bool LocalizationSource::remove_term(std::string_view key) {
    const auto it = std::find_if(terms.begin(), terms.end(), [&](const TermDefinition& t) { return t.key == key; });
    if (it == terms.end()) return false;
    terms.erase(it);
    for (auto& [code, table] : tables) (void)table.remove(key);
    return true;
}
bool LocalizationSource::rename_term(std::string_view from, std::string_view to) {
    if (from == to || term(to) != nullptr) return false;
    const auto it = std::find_if(terms.begin(), terms.end(), [&](const TermDefinition& t) { return t.key == from; });
    if (it == terms.end()) return false;
    it->key = std::string(to);
    for (TermDefinition& t : terms) if (t.speaker == from) t.speaker = std::string(to);
    std::sort(terms.begin(), terms.end(), [](const TermDefinition& a, const TermDefinition& b) { return a.key < b.key; });
    for (auto& [code, table] : tables) {
        const TermEntry* e = table.find(from);
        if (e == nullptr) continue;
        TermEntry moved = *e;
        moved.key = std::string(to);
        (void)table.remove(from);
        table.entries().emplace(std::string(to), std::move(moved));
    }
    return true;
}
const LanguageDefinition* LocalizationSource::language(std::string_view code) const noexcept JAGE_LIFETIMEBOUND { for (const LanguageDefinition& l : languages) if (language_equal(l.code, code)) return &l; return nullptr; }
LanguageDefinition& LocalizationSource::add_language(std::string_view code, std::string_view display_name) JAGE_LIFETIMEBOUND {
    for (LanguageDefinition& l : languages) if (language_equal(l.code, code)) return l;
    LanguageDefinition l;
    l.code = language_normalize(code);
    l.name = display_name.empty() ? l.code : std::string(display_name);
    l.right_to_left = language_is_right_to_left(l.code);
    languages.push_back(l);
    LanguageTable& created = tables[l.code];
    created.set_code(l.code);
    return languages.back();
}
LanguageTable* LocalizationSource::table(std::string_view code) noexcept JAGE_LIFETIMEBOUND { const std::string n = language_normalize(code); const auto it = tables.find(n); return it == tables.end() ? nullptr : &it->second; }
const LanguageTable* LocalizationSource::table(std::string_view code) const noexcept JAGE_LIFETIMEBOUND { const std::string n = language_normalize(code); const auto it = tables.find(n); return it == tables.end() ? nullptr : &it->second; }

Value LocalizationSource::to_json() const {
    Object root;
    root.emplace_back("format", Value("jage-localization"));
    root.emplace_back("version", Value(1));
    root.emplace_back("name", Value(name));
    root.emplace_back("case_insensitive", Value(case_insensitive));
    root.emplace_back("missing_policy", Value(missing_policy == MissingPolicy::Fallback ? "fallback" : missing_policy == MissingPolicy::ShowTerm ? "show-term" : missing_policy == MissingPolicy::Empty ? "empty" : "show-warning"));
    root.emplace_back("base_language", Value(base_language));
    Array langs;
    for (const LanguageDefinition& l : languages) { Object o; o.emplace_back("code", Value(l.code)); o.emplace_back("name", Value(l.name)); o.emplace_back("native_name", Value(l.native_name)); o.emplace_back("enabled", Value(l.enabled)); o.emplace_back("right_to_left", Value(l.right_to_left)); Array fb; for (const std::string& f : l.fallbacks) fb.emplace_back(f); o.emplace_back("fallbacks", Value(std::move(fb))); langs.emplace_back(std::move(o)); }
    root.emplace_back("languages", Value(std::move(langs)));
    Object ts;
    for (const TermDefinition& t : terms) { Object o; o.emplace_back("type", Value(std::string(term_type_name(t.type)))); if (!t.description.empty()) o.emplace_back("description", Value(t.description)); if (!t.category.empty()) o.emplace_back("category", Value(t.category)); if (t.max_length > 0) o.emplace_back("max_length", Value(t.max_length)); if (t.voiced) o.emplace_back("voiced", Value(true)); if (!t.speaker.empty()) o.emplace_back("speaker", Value(t.speaker)); ts.emplace_back(t.key, Value(std::move(o))); }
    root.emplace_back("terms", Value(std::move(ts)));
    return Value(std::move(root));
}

bool LocalizationSource::from_json(const Value& v, std::string& error) {
    if (get_string(v, "format") != "jage-localization") { error = "not a jage-localization file"; return false; }
    if (core::newer_format(v, "jage-localization", error)) return false;
    name = get_string(v, "name");
    if (const Value* c = v.find("case_insensitive")) case_insensitive = c->as_bool();
    const std::string policy = get_string(v, "missing_policy");
    missing_policy = policy == "show-term" ? MissingPolicy::ShowTerm : policy == "empty" ? MissingPolicy::Empty : policy == "show-warning" ? MissingPolicy::ShowWarning : MissingPolicy::Fallback;
    base_language = get_string(v, "base_language");
    languages.clear();
    if (const Value* langs = v.find("languages")) for (const Value& o : langs->as_array()) {
        LanguageDefinition l;
        l.code = get_string(o, "code"); l.name = get_string(o, "name"); l.native_name = get_string(o, "native_name");
        if (const Value* e = o.find("enabled")) l.enabled = e->as_bool();
        if (const Value* r = o.find("right_to_left")) l.right_to_left = r->as_bool();
        if (const Value* fb = o.find("fallbacks")) for (const Value& f : fb->as_array()) l.fallbacks.push_back(f.as_string());
        languages.push_back(std::move(l));
    }
    terms.clear();
    if (const Value* ts = v.find("terms")) for (const auto& [key, o] : ts->as_object()) {
        TermDefinition t;
        t.key = key;
        (void)parse_term_type(get_string(o, "type"), t.type);
        t.description = get_string(o, "description");
        t.category = get_string(o, "category");
        if (const Value* m = o.find("max_length")) t.max_length = static_cast<int>(m->as_int());
        if (const Value* voiced = o.find("voiced"); voiced != nullptr && voiced->type() == core::json::Type::Bool) t.voiced = voiced->as_bool();
        t.speaker = get_string(o, "speaker");
        terms.push_back(std::move(t));
    }
    std::sort(terms.begin(), terms.end(), [](const TermDefinition& a, const TermDefinition& b) { return a.key < b.key; });
    return true;
}

namespace {
// a code names <code>.json beside source.json: one part that folds to itself
bool code_is_file_name(std::string_view code) {
    std::string folded, error;
    return platform::fold_relative(code, folded, error) && folded == code && folded.find('/') == std::string::npos && folded.find('\\') == std::string::npos;
}
}  // namespace

bool LocalizationSource::load(std::string_view dir, std::string& error) {
    std::string text;
    if (!platform::read_text(platform::join(dir, "source.json"), text)) { error = "no source.json in " + std::string(dir); return false; }
    Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr)) { error = "source.json: " + perr.message; return false; }
    if (!from_json(v, error)) return false;
    folder = std::string(dir);
    tables.clear();
    for (const LanguageDefinition& l : languages) {
        if (!code_is_file_name(l.code)) { error = "the language code " + platform::detail::quoted(l.code) + " is no file name of its own"; return false; }
        LanguageTable& t = tables[language_normalize(l.code)];
        t.set_code(language_normalize(l.code));
        if (!platform::read_text(platform::join(dir, l.code + ".json"), text)) continue;
        Value lv;
        if (!core::json::parse(text, lv, perr)) { error = l.code + ".json: " + perr.message; return false; }
        if (!t.from_json(lv, error)) return false;
    }
    return true;
}

bool LocalizationSource::load_table_file(std::string_view file_path, std::string_view expected_code, LanguageTable& out, std::string& error) {
    const std::string norm = language_normalize(expected_code);
    if (norm.empty()) { error = "empty language code"; return false; }
    std::string text;
    if (!platform::read_text(file_path, text)) { error = "cannot read " + std::string(file_path); return false; }
    Value lv;
    core::json::ParseError perr;
    if (!core::json::parse(text, lv, perr)) { error = std::string(file_path) + ": " + perr.message; return false; }
    LanguageTable parsed;
    if (!parsed.from_json(lv, error)) return false;
    if (!parsed.code().empty() && !language_equal(parsed.code(), norm)) {
        error = "table code mismatch: expected " + norm + ", got " + parsed.code();
        return false;
    }
    parsed.set_code(norm);
    out = std::move(parsed);
    return true;
}

bool LocalizationSource::load_table(std::string_view dir, std::string_view code, LanguageTable& out, std::string& error) {
    if (dir.empty()) { error = "empty localization folder"; return false; }
    if (!code_is_file_name(code)) { error = "the language code " + platform::detail::quoted(code) + " is no file name of its own"; return false; }
    return load_table_file(platform::join(dir, std::string(code) + ".json"), code, out, error);
}

bool LocalizationSource::replace_table(std::string_view code, LanguageTable table) {
    const std::string norm = language_normalize(code);
    if (norm.empty()) return false;
    table.set_code(norm);
    for (auto it = tables.begin(); it != tables.end();) {
        if (it->first != norm && language_equal(it->first, norm)) it = tables.erase(it);
        else ++it;
    }
    tables[norm] = std::move(table);
    return true;
}

bool LocalizationSource::save(std::string_view dir, std::string& error) const {
    if (!platform::create_directories(dir)) { error = "cannot create " + std::string(dir); return false; }
    if (!platform::write_text(platform::join(dir, "source.json"), core::json::write(to_json()) + "\n")) { error = "cannot write source.json"; return false; }
    const auto file_code_for = [&](std::string_view code) -> std::string {
        if (const LanguageDefinition* def = language(code); def != nullptr && !def->code.empty()) return def->code;
        return std::string(code);
    };
    for (const auto& [code, table] : tables) {
        const std::string file_code = file_code_for(code);
        if (!code_is_file_name(file_code)) { error = "the language code " + platform::detail::quoted(file_code) + " is no file name of its own"; return false; }
    }
    for (const auto& [code, table] : tables) {
        const std::string file_code = file_code_for(code);
        if (!platform::write_text(platform::join(dir, file_code + ".json"), core::json::write(table.to_json()) + "\n")) { error = "cannot write " + file_code + ".json"; return false; }
    }
    return true;
}

// ---- manager ----------------------------------------------------------

namespace {
std::atomic<std::uint64_t> g_next_table_load_id{1};
}  // namespace

std::uint64_t LocalizationManager::next_table_load_id() noexcept {
    return g_next_table_load_id.fetch_add(1, std::memory_order_relaxed);
}

struct LocalizationManager::TableLoadState {
    struct Target {
        std::weak_ptr<LocalizationSource> source;
        const LocalizationSource* identity = nullptr;
        std::string file_code;
        std::string folder_or_file;
        bool is_file = false;
        std::function<bool(LanguageTable&, std::string&)> custom_loader;
    };
    struct Job {
        std::uint64_t id = 0;
        std::string language;
        std::vector<Target> targets;
        std::vector<LanguageTable> loaded;
        std::string error;
        bool ok = false;
        std::atomic<bool> done{false};
        std::atomic<bool> cancelled{false};
        bool settled = false;
        TableLoadStatus status = TableLoadStatus::Pending;
        bool applied = false;
    };
    struct Slot {
        std::shared_ptr<Job> job;
        std::thread fallback_thread;
        Slot() = default;
        explicit Slot(std::shared_ptr<Job> j) : job(std::move(j)) {}
        Slot(Slot&&) noexcept = default;
        Slot& operator=(Slot&&) noexcept = default;
        Slot(const Slot&) = delete;
        Slot& operator=(const Slot&) = delete;
        ~Slot() {
            if (job) job->cancelled.store(true, std::memory_order_release);
            if (fallback_thread.joinable()) {
                const core::LoadWait held("waiting for a language table load to stop", job ? std::string_view(job->language) : std::string_view());
                fallback_thread.join();
            }
        }
    };
    struct Key {
        const LocalizationSource* source = nullptr;
        std::string language;
        bool operator<(const Key& o) const noexcept { return source != o.source ? source < o.source : language < o.language; }
    };
    std::vector<Slot> slots;
    std::map<Key, std::uint64_t> latest_request;
    static void run_job(const std::shared_ptr<Job>& job);
};

LocalizationManager::LocalizationManager() = default;
LocalizationManager::~LocalizationManager() { cancel_all_table_loads(); }
LocalizationManager::LocalizationManager(LocalizationManager&& other) noexcept = default;
LocalizationManager& LocalizationManager::operator=(LocalizationManager&& other) noexcept {
    if (this != &other) {
        cancel_all_table_loads();
        sources_ = std::move(other.sources_);
        priorities_ = std::move(other.priorities_);
        language_ = std::move(other.language_);
        listeners_ = std::move(other.listeners_);
        next_listener_ = other.next_listener_;
        version_ = other.version_;
        table_loads_ = std::move(other.table_loads_);
        device_language = std::move(other.device_language);
        load_preference = std::move(other.load_preference);
        save_preference = std::move(other.save_preference);
        specialization_resolver = std::move(other.specialization_resolver);
        global_parameters = std::move(other.global_parameters);
        plural_marker_priority = other.plural_marker_priority;
    }
    return *this;
}

void LocalizationManager::add_source(std::shared_ptr<LocalizationSource> source, int priority) {
    sources_.push_back(std::move(source));
    priorities_.push_back(priority);
    // stable sort by priority descending
    std::vector<std::size_t> idx(sources_.size());
    for (std::size_t i = 0; i < idx.size(); ++i) idx[i] = i;
    std::stable_sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) { return priorities_[a] > priorities_[b]; });
    std::vector<std::shared_ptr<LocalizationSource>> s2;
    std::vector<int> p2;
    for (const std::size_t i : idx) { s2.push_back(sources_[i]); p2.push_back(priorities_[i]); }
    sources_ = std::move(s2);
    priorities_ = std::move(p2);
    ++version_;
    notify();
}

void LocalizationManager::clear_sources() {
    if (sources_.empty()) return;
    sources_.clear();
    priorities_.clear();
    ++version_;
    notify();
}

std::vector<std::string> LocalizationManager::languages() const {
    std::vector<std::string> out;
    for (const auto& s : sources_) for (const LanguageDefinition& l : s->languages) if (l.enabled && std::find_if(out.begin(), out.end(), [&](const std::string& c) { return language_equal(c, l.code); }) == out.end()) out.push_back(l.code);
    return out;
}
std::vector<std::string> LocalizationManager::language_names() const {
    std::vector<std::string> out;
    for (const std::string& code : languages()) { std::string name = code; for (const auto& s : sources_) if (const LanguageDefinition* l = s->language(code)) { name = l->native_name.empty() ? l->name : l->native_name; break; } out.push_back(name); }
    return out;
}

bool LocalizationManager::set_language(std::string_view code) {
    const std::string wanted = language_normalize(code);
    std::string best;
    int best_score = 0;
    for (const std::string& c : languages()) { const int score = language_match_score(wanted, c); if (score > best_score) { best = c; best_score = score; } }
    if (best.empty()) { const std::vector<std::string> all = languages(); if (all.empty()) return false; best = all.front(); }
    const bool changed = !language_equal(best, language_);
    language_ = best;
    if (changed) { ++version_; if (save_preference) save_preference(language_); notify(); }
    return best_score > 0;
}

void LocalizationManager::select_initial_language() {
    std::string pref = load_preference ? load_preference() : std::string();
    if (!pref.empty() && set_language(pref)) return;
    std::string device = device_language ? device_language() : std::string();
    if (!device.empty() && set_language(device)) return;
    const std::vector<std::string> all = languages();
    if (!all.empty()) (void)set_language(all.front());
}

bool LocalizationManager::has_term(std::string_view key) const { for (const auto& s : sources_) if (s->term(key) != nullptr) return true; return false; }

bool LocalizationManager::find(std::string_view key, std::string_view language, Found& out, bool allow_fallback, bool with_voice) const {
    for (const auto& s : sources_) {
        const TermDefinition* def = s->case_insensitive ? s->term(key) : nullptr;  // the tables know an exact key by themselves
        const std::string_view actual = def != nullptr ? std::string_view(def->key) : key;
        const auto has = [&](std::string_view code) {
            const LanguageTable* t = s->table(code);
            const TermEntry* e = t != nullptr ? t->find(actual) : nullptr;
            if (e == nullptr || !(with_voice ? !e->voice.clip.empty() : e->has_content())) return false;
            out = Found{e, s.get(), std::string(code)};
            return true;
        };
        if (has(language)) return true;
        if (!allow_fallback || s->missing_policy != MissingPolicy::Fallback) continue;
        // the language's fallback chain, then languages with the same base, then any language with the term
        if (const LanguageDefinition* l = s->language(language)) for (const std::string& fb : l->fallbacks) if (has(fb)) return true;
        const std::string base = language_base(language);
        for (const LanguageDefinition& l : s->languages) if (!language_equal(l.code, language) && language_base(l.code) == base && has(l.code)) return true;
        if (!s->base_language.empty() && has(s->base_language)) return true;
        for (const LanguageDefinition& l : s->languages) if (has(l.code)) return true;
    }
    return false;
}

bool LocalizationManager::asset_candidates(std::string_view key, std::vector<LocalizedAssetCandidate>& out, std::string_view specialization) const {
    out.clear();
    if (key.empty()) return false;
    const std::string spec = !specialization.empty() ? std::string(specialization) : (specialization_resolver ? specialization_resolver() : std::string());
    for (const auto& s : sources_) {
        const TermDefinition* def = s->term(key);
        const std::string_view actual = (s->case_insensitive && def != nullptr) ? std::string_view(def->key) : key;
        const bool has_def = def != nullptr;
        const TermType declared = has_def ? def->type : TermType::Text;
        std::vector<std::string> visited_langs;
        const auto visit = [&](std::string_view code, bool is_fallback) {
            if (code.empty()) return;
            for (const std::string& seen : visited_langs) if (language_equal(seen, code)) return;
            visited_langs.emplace_back(code);
            const LanguageTable* t = s->table(code);
            const TermEntry* e = t != nullptr ? t->find(actual) : nullptr;
            if (e == nullptr) return;
            const SpecializedValue* sv = spec.empty() ? nullptr : e->specialization(spec);
            const std::string& val = (sv != nullptr && !sv->value.empty()) ? sv->value : e->value;
            if (val.empty()) return;
            for (const LocalizedAssetCandidate& prev : out) {
                if (language_equal(prev.language, code) && prev.value == val) return;
            }
            out.push_back(LocalizedAssetCandidate{val, std::string(code), declared, has_def, is_fallback});
        };
        visit(language_, false);
        if (s->missing_policy == MissingPolicy::Fallback) {
            if (const LanguageDefinition* l = s->language(language_)) {
                for (const std::string& fb : l->fallbacks) visit(fb, true);
            }
            const std::string base = language_base(language_);
            for (const LanguageDefinition& l : s->languages) {
                if (!language_equal(l.code, language_) && language_base(l.code) == base) visit(l.code, true);
            }
            if (!s->base_language.empty()) visit(s->base_language, true);
            for (const LanguageDefinition& l : s->languages) visit(l.code, true);
        }
    }
    return !out.empty();
}

bool LocalizationManager::localize_asset(std::string_view key, LocalizedAssetCandidate& out, std::string_view specialization) const {
    std::vector<LocalizedAssetCandidate> all;
    if (!asset_candidates(key, all, specialization)) return false;
    out = std::move(all.front());
    return true;
}

bool LocalizationManager::voice(std::string_view key, VoicedLine& out) const {
    Found spoken{}, shown{};
    if (!find(key, language_, spoken, true, true)) return false;
    out = VoicedLine{};
    out.term = spoken.entry->key;
    out.clip = spoken.entry->voice.clip;
    out.spoken = spoken.entry->value;
    out.spoken_language = spoken.language;
    const bool read = find(key, language_, shown, true);
    out.shown = read ? shown.entry->value : out.spoken;
    out.shown_language = read ? shown.language : out.spoken_language;
    if (const TermDefinition* d = spoken.source->term(key); d != nullptr) out.speaker = d->speaker;
    return true;
}

std::string LocalizationManager::resolve_text(const Found& f, std::string_view key, const LookupOptions& options) const {
    const TermEntry& e = *f.entry;
    // specialisation: explicit, else the resolver's
    std::string spec(options.specialization);
    if (spec.empty() && specialization_resolver) spec = specialization_resolver();
    const SpecializedValue* sv = spec.empty() ? nullptr : e.specialization(spec);
    const std::string& base_value = sv != nullptr && (!sv->value.empty() || !sv->plurals.empty()) ? sv->value : e.value;
    const std::vector<PluralForm>& plurals = sv != nullptr && !sv->plurals.empty() ? sv->plurals : e.plurals;
    const std::vector<PluralForm>& ordinals = sv != nullptr && !sv->ordinals.empty() ? sv->ordinals : e.ordinals;
    // the plural count: explicit, else the I2 rule over the entry's texts
    PluralOperands count;
    bool has_count = options.has_count;
    if (has_count) count = options.count;
    else if (options.parameters != nullptr || !global_parameters.empty()) {
        PluralCountScan scan;
        parameter_scan_plural_count(base_value, options.parameters, global_parameters, plural_marker_priority, scan);
        for (const PluralForm& pf : plurals) parameter_scan_plural_count(pf.text, options.parameters, global_parameters, plural_marker_priority, scan);
        for (const PluralForm& pf : ordinals) parameter_scan_plural_count(pf.text, options.parameters, global_parameters, plural_marker_priority, scan);
        has_count = scan.count(count);
    }
    std::string text = base_value;
    if (has_count) {
        std::string selected;
        if (options.ordinal ? plural_forms_select(ordinals, f.language, count, true, selected) : plural_forms_select(plurals, f.language, count, false, selected)) text = selected;
    }
    const auto localize_term = [this, key](std::string_view term) -> std::string { if (term == key) return std::string(); LookupOptions o; o.not_found_as_empty = true; return localize(term, o); };
    return parameter_apply(text, options.parameters, global_parameters, localize_term, false, f.language);
}

std::string LocalizationManager::localize(std::string_view key, const LookupOptions& options) const {
    Found f{};
    if (find(key, language_, f, true)) return resolve_text(f, key, options);
    if (options.not_found_as_empty) return {};
    MissingPolicy policy = MissingPolicy::ShowTerm;
    if (!sources_.empty()) policy = sources_.front()->missing_policy;
    switch (policy) {
        case MissingPolicy::Empty: return {};
        case MissingPolicy::ShowWarning: return "<!-Missing Translation [" + std::string(key) + "]-!>";
        default: return std::string(key);
    }
}

std::string LocalizationManager::localize_plural(std::string_view key, std::int64_t count, const Parameters* parameters) const {
    LookupOptions o;
    o.parameters = parameters;
    o.has_count = true;
    o.count = PluralOperands::from_integer(count);
    Parameters with_count;
    if (parameters == nullptr) { with_count.set("count", count).add(count); o.parameters = &with_count; }
    return localize(key, o);
}
std::string LocalizationManager::localize_ordinal(std::string_view key, std::int64_t count, const Parameters* parameters) const {
    LookupOptions o;
    o.parameters = parameters;
    o.has_count = true;
    o.ordinal = true;
    o.count = PluralOperands::from_integer(count);
    Parameters with_count;
    if (parameters == nullptr) { with_count.set("count", count).add(count); o.parameters = &with_count; }
    return localize(key, o);
}

std::vector<std::string> LocalizationManager::parameter_names(std::string_view key) const {
    std::vector<std::string> names;
    Found f{};
    if (!find(key, language_, f, true)) return names;
    const auto add = [&names](std::string_view text) {
        for (std::string& n : parameter_referenced_names(text)) if (std::find(names.begin(), names.end(), n) == names.end()) names.push_back(std::move(n));
    };
    const auto add_forms = [&add](const std::string& value, const std::vector<PluralForm>& plurals, const std::vector<PluralForm>& ordinals) {
        add(value);
        for (const PluralForm& pf : plurals) add(pf.text);
        for (const PluralForm& pf : ordinals) add(pf.text);
    };
    add_forms(f.entry->value, f.entry->plurals, f.entry->ordinals);
    for (const SpecializedValue& sv : f.entry->specializations) add_forms(sv.value, sv.plurals, sv.ordinals);
    return names;
}

bool LocalizationManager::is_right_to_left() const {
    for (const auto& s : sources_) if (const LanguageDefinition* l = s->language(language_)) return l->right_to_left;
    return language_is_right_to_left(language_);
}

std::uint64_t LocalizationManager::on_changed(std::function<void()> fn) { const std::uint64_t id = next_listener_++; listeners_.emplace_back(id, std::move(fn)); return id; }
void LocalizationManager::remove_changed(std::uint64_t id) { listeners_.erase(std::remove_if(listeners_.begin(), listeners_.end(), [&](const auto& p) { return p.first == id; }), listeners_.end()); }
void LocalizationManager::notify() { const auto copy = listeners_; for (const auto& [id, fn] : copy) fn(); }

void LocalizationManager::TableLoadState::run_job(const std::shared_ptr<Job>& job) {
    JAGE_PROFILE_ZONE("text.loc_table_load", "localization");
    if (job->cancelled.load(std::memory_order_acquire)) {
        job->ok = false;
        job->done.store(true, std::memory_order_release);
        return;
    }
    std::vector<LanguageTable> tables;
    tables.reserve(job->targets.size());
    std::string error;
    bool all_ok = !job->targets.empty();
    for (const auto& target : job->targets) {
        if (job->cancelled.load(std::memory_order_acquire)) { all_ok = false; break; }
        LanguageTable parsed;
        bool ok = false;
        if (target.custom_loader) {
            ok = target.custom_loader(parsed, error);
            if (ok) parsed.set_code(job->language);
        } else if (target.is_file) {
            ok = LocalizationSource::load_table_file(target.folder_or_file, job->language, parsed, error);
        } else {
            ok = LocalizationSource::load_table(target.folder_or_file, target.file_code, parsed, error);
        }
        if (!ok) { all_ok = false; break; }
        tables.push_back(std::move(parsed));
    }
    if (all_ok && !job->cancelled.load(std::memory_order_acquire)) {
        job->loaded = std::move(tables);
        job->ok = true;
    } else {
        job->ok = false;
        if (!error.empty()) job->error = std::move(error);
    }
    job->done.store(true, std::memory_order_release);
}

std::uint64_t LocalizationManager::load_language_table_async(std::string_view code, std::shared_ptr<LocalizationSource> source, std::string_view path, std::string* error_out) {
    if (error_out != nullptr) error_out->clear();
    const auto fail = [&](std::string msg) -> std::uint64_t {
        if (error_out != nullptr) *error_out = std::move(msg);
        return 0;
    };
    const std::string norm = language_normalize(code);
    if (norm.empty()) return fail("empty language code");
    const bool path_is_file = path.size() >= 5 && path.ends_with(".json");
    std::vector<std::shared_ptr<LocalizationSource>> matched;
    if (source != nullptr) {
        if (std::find(sources_.begin(), sources_.end(), source) == sources_.end()) return fail("localization source is not registered");
        matched.push_back(std::move(source));
    } else {
        for (const auto& s : sources_)
            if (s->language(norm) != nullptr || s->table(norm) != nullptr) matched.push_back(s);
    }
    if (matched.empty()) return fail("no localization source lists language '" + norm + "'");
    if (path_is_file && matched.size() > 1) return fail("single table file path cannot target multiple localization sources");
    if (!table_loads_) table_loads_ = std::make_unique<TableLoadState>();
    auto job = std::make_shared<TableLoadState::Job>();
    job->language = norm;
    for (const auto& s : matched) {
        const LanguageDefinition* def = s->language(norm);
        const std::string file_code = def != nullptr ? def->code : norm;
        const std::string location = !path.empty() ? std::string(path) : s->folder;
        if (location.empty()) return fail("localization source '" + s->name + "' has no folder");
        if (!path_is_file && !code_is_file_name(file_code)) return fail("the language code " + platform::detail::quoted(file_code) + " is no file name of its own");
        job->targets.push_back(TableLoadState::Target{s, s.get(), file_code, location, path_is_file, {}});
    }
    job->id = next_table_load_id();
    for (const auto& target : job->targets) table_loads_->latest_request[TableLoadState::Key{target.identity, norm}] = job->id;
    table_loads_->slots.emplace_back(job);
    if (jobs::started()) {
        jobs::JobDesc desc;
        desc.name = "loc-table-load";
        desc.subsystem = "localization";
        desc.background = true;
        desc.ahead = true;
        desc.fn = [job] { TableLoadState::run_job(job); };
        jobs::run(std::move(desc));
    } else {
        table_loads_->slots.back().fallback_thread = std::thread([job] { TableLoadState::run_job(job); });
    }
    return job->id;
}

std::uint64_t LocalizationManager::load_language_table_async(std::string_view code, std::shared_ptr<LocalizationSource> source, std::function<bool(LanguageTable&, std::string&)> loader, std::string* error_out) {
    if (error_out != nullptr) error_out->clear();
    const auto fail = [&](std::string msg) -> std::uint64_t {
        if (error_out != nullptr) *error_out = std::move(msg);
        return 0;
    };
    const std::string norm = language_normalize(code);
    if (norm.empty()) return fail("empty language code");
    if (source == nullptr) return fail("missing localization source");
    if (!loader) return fail("missing table loader");
    if (std::find(sources_.begin(), sources_.end(), source) == sources_.end()) return fail("localization source is not registered");
    if (!table_loads_) table_loads_ = std::make_unique<TableLoadState>();
    auto job = std::make_shared<TableLoadState::Job>();
    job->id = next_table_load_id();
    job->language = norm;
    const LanguageDefinition* def = source->language(norm);
    const std::string file_code = def != nullptr ? def->code : norm;
    job->targets.push_back(TableLoadState::Target{source, source.get(), file_code, {}, true, std::move(loader)});
    table_loads_->latest_request[TableLoadState::Key{source.get(), norm}] = job->id;
    table_loads_->slots.emplace_back(job);
    if (jobs::started()) {
        jobs::JobDesc desc;
        desc.name = "loc-table-load";
        desc.subsystem = "localization";
        desc.background = true;
        desc.ahead = true;
        desc.fn = [job] { TableLoadState::run_job(job); };
        jobs::run(std::move(desc));
    } else {
        table_loads_->slots.back().fallback_thread = std::thread([job] { TableLoadState::run_job(job); });
    }
    return job->id;
}

bool LocalizationManager::cancel_table_load(std::uint64_t request_id) {
    if (!table_loads_ || request_id == 0) return false;
    for (TableLoadState::Slot& slot : table_loads_->slots) {
        if (slot.job->id != request_id) continue;
        if (slot.job->settled) return false;
        slot.job->cancelled.store(true, std::memory_order_release);
        slot.job->status = TableLoadStatus::Cancelled;
        return true;
    }
    return false;
}

std::vector<TableLoadResult> LocalizationManager::drain_cancelled_table_loads(std::string_view reason) {
    std::vector<TableLoadResult> out;
    if (!table_loads_) return out;
    out.reserve(table_loads_->slots.size());
    for (TableLoadState::Slot& slot : table_loads_->slots) {
        const std::shared_ptr<TableLoadState::Job>& job = slot.job;
        job->cancelled.store(true, std::memory_order_release);
        if (job->settled) {
            out.push_back(TableLoadResult{job->id, job->status, job->language, job->error, job->applied});
        } else {
            const std::string why = reason.empty() ? std::string("cancelled") : std::string(reason);
            out.push_back(TableLoadResult{job->id, TableLoadStatus::Cancelled, job->language, why, false});
        }
    }
    table_loads_->slots.clear();
    table_loads_->latest_request.clear();
    return out;
}

void LocalizationManager::cancel_all_table_loads() {
    (void)drain_cancelled_table_loads({});
}

std::size_t LocalizationManager::poll_table_loads() {
    if (!table_loads_ || table_loads_->slots.empty()) return 0;
    std::size_t applied_count = 0;
    for (TableLoadState::Slot& slot : table_loads_->slots) {
        const std::shared_ptr<TableLoadState::Job>& job = slot.job;
        if (job->settled || !job->done.load(std::memory_order_acquire)) continue;
        if (slot.fallback_thread.joinable()) slot.fallback_thread.join();
        job->settled = true;
        if (job->cancelled.load(std::memory_order_acquire)) {
            job->status = TableLoadStatus::Cancelled;
            job->loaded.clear();
            continue;
        }
        bool superseded = false;
        for (const auto& target : job->targets) {
            const auto it = table_loads_->latest_request.find(TableLoadState::Key{target.identity, job->language});
            if (it == table_loads_->latest_request.end() || it->second != job->id) { superseded = true; break; }
        }
        if (superseded) {
            job->status = TableLoadStatus::Cancelled;
            job->error = "superseded by a newer load request";
            job->loaded.clear();
            continue;
        }
        if (!job->ok || job->loaded.size() != job->targets.size()) {
            job->status = TableLoadStatus::Failed;
            job->loaded.clear();
            continue;
        }
        std::vector<std::shared_ptr<LocalizationSource>> live;
        live.reserve(job->targets.size());
        bool all_live = true;
        for (const auto& target : job->targets) {
            std::shared_ptr<LocalizationSource> s = target.source.lock();
            if (!s || std::find(sources_.begin(), sources_.end(), s) == sources_.end()) { all_live = false; break; }
            live.push_back(std::move(s));
        }
        if (!all_live) {
            job->status = TableLoadStatus::Cancelled;
            job->loaded.clear();
            continue;
        }
        {
            JAGE_PROFILE_ZONE("text.loc_table_apply", "localization");
            for (std::size_t i = 0; i < live.size(); ++i) {
                if (live[i]->language(job->language) == nullptr) (void)live[i]->add_language(job->language);
                (void)live[i]->replace_table(job->language, std::move(job->loaded[i]));
            }
        }
        job->loaded.clear();
        job->status = TableLoadStatus::Ready;
        job->applied = true;
        ++applied_count;
    }
    if (applied_count > 0) {
        ++version_;
        notify();
    }
    return applied_count;
}

TableLoadResult LocalizationManager::table_load_status(std::uint64_t request_id) const {
    TableLoadResult out{};
    if (!table_loads_ || request_id == 0) return out;
    for (const TableLoadState::Slot& slot : table_loads_->slots) {
        const std::shared_ptr<TableLoadState::Job>& job = slot.job;
        if (job->id != request_id) continue;
        out.id = job->id;
        out.language = job->language;
        if (job->settled) {
            out.status = job->status;
            out.error = job->error;
            out.applied = job->applied;
        } else {
            out.status = job->cancelled.load(std::memory_order_acquire) ? TableLoadStatus::Cancelled : TableLoadStatus::Pending;
        }
        return out;
    }
    return out;
}

void LocalizationManager::forget_table_load(std::uint64_t request_id) {
    if (!table_loads_ || request_id == 0) return;
    for (auto it = table_loads_->slots.begin(); it != table_loads_->slots.end(); ++it) {
        if (it->job->id != request_id) continue;
        it->job->cancelled.store(true, std::memory_order_release);
        if (it->fallback_thread.joinable()) {
            const core::LoadWait held("waiting for a language table load to stop", it->job->language);
            it->fallback_thread.join();
        }
        table_loads_->slots.erase(it);
        return;
    }
}

bool LocalizationManager::wait_table_load(std::uint64_t request_id, TableLoadResult& out) {
    if (!table_loads_ || request_id == 0) { out = {}; return false; }
    std::shared_ptr<TableLoadState::Job> target;
    for (const TableLoadState::Slot& slot : table_loads_->slots) if (slot.job->id == request_id) { target = slot.job; break; }
    if (!target) { out = {}; return false; }
    {
        const core::LoadWait held("waiting for a language table load", target->language);
        while (!target->done.load(std::memory_order_acquire)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    (void)poll_table_loads();
    out = table_load_status(request_id);
    return out.status == TableLoadStatus::Ready && out.applied;
}

}  // namespace jage::text
