// File transactions (manual 14): plan, keep, journal, apply, roll back, undo and redo by comparison.
#include "jage/editor/file_transaction.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"

namespace jage::editor {
namespace {
using core::ContentHash;
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

// A test may take its hook away while a save's thread is in it: the thread keeps the one it calls.
struct FaultHook {
    std::mutex mutex;
    std::shared_ptr<const std::function<FileFault(std::string_view)>> f;
};
FaultHook& fault_hook() { static FaultHook h; return h; }
FileFault fault(const std::string& at) {
    std::shared_ptr<const std::function<FileFault(std::string_view)>> f;
    { const std::lock_guard lock(fault_hook().mutex); f = fault_hook().f; }
    return f != nullptr && *f ? (*f)(at) : FileFault::None;
}

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; }
// A virus scanner, an indexer or a network drive holds a file for a moment: what fails is tried again, for two seconds in all, and said once.
class Patience {
public:
    template <class Try, class Final> bool operator()(const std::string& what, Try&& attempt, Final&& final) {
        for (;;) {
            if (attempt()) return true;
            const std::int64_t now = platform::monotonic_ns();
            if (until_ == 0) until_ = now + 2'000'000'000;
            if (final() || now >= until_) return false;
            if (!told_) core::emit(core::Severity::Warning, "files", what + " cannot be changed at this moment: trying again for up to two seconds");
            told_ = true;
            platform::sleep_ns(20'000'000);
        }
    }
private:
    std::int64_t until_ = 0;
    bool told_ = false;
};
std::string folded(std::string_view s) { std::string out(s); for (char& c : out) c = lower(c); return out; }
std::string parent_of(std::string_view path) { const std::size_t slash = path.rfind('/'); return slash == std::string_view::npos ? std::string() : std::string(path.substr(0, slash)); }
std::string name_of(std::string_view path) { return std::string(path.substr(path.rfind('/') + 1)); }
bool inside(std::string_view path, std::string_view folder) { return path.size() > folder.size() && path.starts_with(folder) && path[folder.size()] == '/'; }
bool within(std::string_view path, std::string_view folder) { return path == folder || inside(path, folder); }
bool there(const std::string& full) { return platform::exists(full) || platform::is_link(full); }
bool missing(const std::string& full) { return platform::detail::entry_kind(full) == platform::detail::EntryKind::Missing; }  // not so for what cannot be looked at

// ---- the names of files on their way ----
constexpr std::string_view kOnTheWay = ".tmp-";
std::size_t digits(std::string_view s) { return std::min(s.find_first_not_of("0123456789"), s.size()); }
// The process in "<process>-<number>", as platform::temp_sibling ends a name; 0 for any other text.
std::uint32_t made_by(std::string_view end) {
    const std::size_t process = digits(end);
    if (process == 0 || process > 10 || process + 2 > end.size() || end[process] != '-' || process + 1 + digits(end.substr(process + 1)) != end.size()) return 0;
    return static_cast<std::uint32_t>(std::strtoull(std::string(end.substr(0, process)).c_str(), nullptr, 10));
}
constexpr std::size_t kIdTime = 13;  // the digits an entry's id begins with, its time in milliseconds
std::uint32_t maker_of(std::string_view id) { return digits(id) == kIdTime && id.size() > kIdTime + 1 && id[kIdTime] == '-' ? made_by(id.substr(kIdTime + 1)) : 0; }
// The entry whose new content a file of this name is, whole or half written; empty for every other name.
std::string_view entry_of(std::string_view name) {
    for (std::size_t at = name.find(kOnTheWay, 1); at != std::string_view::npos; at = name.find(kOnTheWay, at + 1)) {
        const std::string_view rest = name.substr(at + kOnTheWay.size()), id = rest.substr(0, rest.find(kOnTheWay));
        if (maker_of(id) == 0 || id.size() - id.rfind('-') < 5) continue;
        if (id.size() == rest.size()) return id;
        // write_text adds a name of its own while it writes: six letters and digits, or as temp_sibling
        const std::string_view half = rest.substr(id.size() + kOnTheWay.size());
        const bool letters = half.size() == 6 && half.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz") == std::string_view::npos;
        if (letters || made_by(half) != 0) return id;
    }
    return {};
}
bool same(const Value& a, const Value& b) { return core::json::write_line(a) == core::json::write_line(b); }

bool hash_file(const std::string& full, ContentHash& out, platform::FileIdentity& id) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file_identity(full, std::uint64_t{1} << 40, bytes, id)) return false;
    out = core::content_hash(std::span<const std::uint8_t>(bytes));
    return true;
}

// Runs fn(0) to fn(count - 1), on several threads when there is enough to do; calls that flush wait for the disk and get a thread each.
constexpr std::size_t kFlushThreads = 16;
void each(std::size_t count, const std::function<void(std::size_t)>& fn, bool flushes = false) {
    const std::size_t threads = flushes ? std::clamp<std::size_t>(count, 1, kFlushThreads) : std::min<std::size_t>({8, platform::usable_threads(), count / 16 + 1});
    struct Shared { const std::function<void(std::size_t)>& fn; std::size_t count; std::atomic<std::size_t> next{0}; } shared{fn, count};
    const auto work = [](void* p) { auto& x = *static_cast<Shared*>(p); for (std::size_t i = x.next.fetch_add(1); i < x.count; i = x.next.fetch_add(1)) x.fn(i); };
    std::vector<platform::ThreadHandle> running(threads - 1);
    std::size_t started = 0;
    while (started < running.size() && platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{1} << 20, work, &shared, running[started])) ++started;
    work(&shared);
    for (std::size_t i = 0; i < started; ++i) platform::join_thread(running[i]);
}

// The hash of every file this run has read, good as long as the file is the same one unchanged: no content is read twice.
class Seen {
public:
    bool hash(const std::string& full, ContentHash& out) {
        platform::FileIdentity now;
        if (known(full, now, out)) return true;
        if (!hash_file(full, out, now)) { const std::string named = named_by(full); return !named.empty() && hash(named, out); }
        learn(full, now, out);
        return true;
    }
    // A copy that holds what is expected, under a name that is free: the source was that content before and is the same file after it.
    bool copy(const std::string& from, const std::string& to, const ContentHash& expected) {
        if (const std::string named = named_by(from); !named.empty()) return copy(named, to, expected);
        ContentHash h;
        platform::FileIdentity now;
        if (!hash(from, h) || h != expected || !platform::create_directories(parent_of(to)) || !platform::copy_file(from, to)) return false;
        if (known(from, now, h) && platform::file_identity(to, now)) { learn(to, now, expected); return true; }
        (void)platform::remove_file(to);
        return false;
    }
    void moved(const std::string& from, const std::string& to, const ContentHash& hash) {
        platform::FileIdentity now;
        { const std::lock_guard lock(mutex_); files_.erase(from); }
        if (platform::file_identity(to, now)) learn(to, now, hash);
    }

private:
    // The file a link names, whose bytes stand for the link where a plan takes one (FilePlan::replaces); empty for anything else.
    static std::string named_by(const std::string& full) { return platform::is_link(full) ? platform::resolved_path(full) : std::string(); }
    bool known(const std::string& full, platform::FileIdentity& now, ContentHash& out) {
        if (!platform::file_identity(full, now)) return false;
        const std::lock_guard lock(mutex_);
        const auto it = files_.find(full);
        if (it == files_.end() || !(it->second.first == now)) return false;
        out = it->second.second;
        return true;
    }
    void learn(const std::string& full, const platform::FileIdentity& id, const ContentHash& hash) { const std::lock_guard lock(mutex_); files_[full] = {id, hash}; }
    std::mutex mutex_;
    std::map<std::string, std::pair<platform::FileIdentity, ContentHash>> files_;
};
std::uint64_t size_of(const std::string& full) { platform::FileInfo info; return platform::stat(full, info) ? info.size : 0; }
std::string hex(const ContentHash& h) { char text[33]; std::snprintf(text, sizeof text, "%016llx%016llx", static_cast<unsigned long long>(h.high), static_cast<unsigned long long>(h.low)); return text; }
ContentHash unhex(std::string_view s) {
    ContentHash h;
    for (std::size_t i = 0; i < s.size() && i < 32; ++i) {
        const char c = s[i];
        const std::uint64_t d = static_cast<std::uint64_t>(c >= 'a' ? c - 'a' + 10 : c - '0') & 15u;
        (i < 16 ? h.high : h.low) = ((i < 16 ? h.high : h.low) << 4) | d;
    }
    return h;
}

// ---- values in a JSON text ----
struct Text {
    std::string_view s;
    std::size_t at = 0;
    void blank() { while (at < s.size() && (s[at] == ' ' || s[at] == '\t' || s[at] == '\n' || s[at] == '\r')) ++at; }
    bool string(std::string& out) {
        blank();
        const std::size_t from = at;
        if (at >= s.size() || s[at] != '"') return false;
        for (++at; at < s.size() && s[at] != '"'; ++at) if (s[at] == '\\') ++at;
        if (at >= s.size()) return false;
        ++at;
        Value v;
        core::json::ParseError error;
        if (!core::json::parse(s.substr(from, at - from), v, error) || v.type() != Type::String) return false;
        out = v.as_string();
        return true;
    }
    bool skip() {
        blank();
        if (at >= s.size()) return false;
        if (s[at] != '{' && s[at] != '[') {
            if (s[at] == '"') { std::string ignored; return string(ignored); }
            while (at < s.size() && std::string_view(",]} \t\r\n").find(s[at]) == std::string_view::npos) ++at;
            return true;
        }
        for (int depth = 0; at < s.size(); ++at) {
            if (s[at] == '"') { std::string ignored; if (!string(ignored)) return false; --at; continue; }
            if (s[at] == '{' || s[at] == '[') ++depth;
            if ((s[at] == '}' || s[at] == ']') && --depth == 0) { ++at; return true; }
        }
        return false;
    }
};
// A pointer's parts: a key, a place in a list, or a field with the value that names an entry.
struct Part { std::string key, field; bool entry = false; };
std::string plain(std::string_view part) {
    std::string out;
    for (std::size_t i = 0; i < part.size(); ++i) {
        if (part[i] != '~' || i + 1 >= part.size()) { out.push_back(part[i]); continue; }
        const char c = part[++i];
        out.push_back(c == '1' ? '/' : c == '2' ? '[' : c == '3' ? ']' : c == '4' ? '=' : '~');
    }
    return out;
}
std::vector<Part> parts_of(std::string_view pointer) {
    std::vector<Part> out;
    while (pointer.starts_with('/')) {
        pointer.remove_prefix(1);
        Part p;
        const std::size_t end = pointer.starts_with('[') ? std::min(pointer.find(']'), pointer.size()) : std::min(pointer.find('/'), pointer.size());
        if (pointer.starts_with('[')) {
            const std::string_view inner = pointer.substr(1, end - 1);
            const std::size_t equal = inner.find('=');
            p.entry = true;
            p.field = plain(inner.substr(0, equal));
            p.key = equal == std::string_view::npos ? std::string() : plain(inner.substr(equal + 1));
            pointer.remove_prefix(std::min(end + 1, pointer.size()));
        } else { p.key = plain(pointer.substr(0, end)); pointer.remove_prefix(end); }
        out.push_back(std::move(p));
    }
    return out;
}
bool names(const Value& entry, const Part& p) {
    const Value* v = entry.type() == Type::Object ? entry.find(p.field) : nullptr;
    if (v == nullptr) return false;
    if (v->type() == Type::String) return v->as_string() == p.key;
    std::string text = core::json::write_line(*v);
    while (text.ends_with('\n')) text.pop_back();
    return text == p.key;
}
// One member of an object or entry of a list in the text: from its key on, and its value.
struct Member { std::size_t start = 0, begin = 0, end = 0; };
struct Holder { std::size_t open = 0, close = 0; bool object = false; std::vector<Member> members; std::size_t found = static_cast<std::size_t>(-1); };
bool parse_part(std::string_view text, Value& out) { core::json::ParseError error; return core::json::parse(text, out, error); }
// The object or list at `at` with the member a part names.
bool read_holder(std::string_view text, std::size_t at, const Part& part, Holder& h) {
    h = {};
    Text t{text, at};
    t.blank();
    if (t.at >= text.size() || (text[t.at] != '{' && text[t.at] != '[')) return false;
    h.open = t.at;
    h.object = text[t.at++] == '{';
    for (;;) {
        t.blank();
        if (t.at >= text.size()) return false;
        if (text[t.at] == '}' || text[t.at] == ']') { h.close = t.at; return true; }
        if (text[t.at] == ',') { ++t.at; continue; }
        Member m;
        m.start = t.at;
        std::string key = std::to_string(h.members.size());
        if (h.object) { if (!t.string(key)) return false; t.blank(); if (t.at >= text.size() || text[t.at++] != ':') return false; t.blank(); }
        m.begin = t.at;
        if (!t.skip()) return false;
        m.end = t.at;
        Value entry;
        if (h.found == static_cast<std::size_t>(-1) && (part.entry ? !h.object && parse_part(text.substr(m.begin, m.end - m.begin), entry) && names(entry, part) : key == part.key)) h.found = h.members.size();
        h.members.push_back(m);
    }
}
std::string written(const Value& v, std::string_view indent) {
    std::string text = indent.empty() ? core::json::write_line(v) : core::json::write(v);
    while (text.ends_with('\n')) text.pop_back();
    if (!indent.empty()) for (std::size_t at = text.find('\n'); at != std::string::npos; at = text.find('\n', at + 1 + indent.size())) text.insert(at + 1, indent);
    return text;
}
constexpr std::size_t kNone = static_cast<std::size_t>(-1);
// The text with one change made. `is` is the side it must hold; 1 changed, 0 holds something else, -1 holds the other side already.
int change_text(std::string& text, const ValueChange& c, bool forward) {
    const std::optional<Value>&is = forward ? c.before : c.after, &to = forward ? c.after : c.before;
    const std::vector<Part> parts = parts_of(c.pointer);
    std::size_t at = text.starts_with("\xEF\xBB\xBF") ? 3 : 0;
    Holder h;
    if (parts.empty()) return 0;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (!read_holder(text, at, parts[i], h)) return 0;
        if (i + 1 == parts.size()) break;
        if (h.found == kNone) return 0;
        at = h.members[h.found].begin;
    }
    const Part& last = parts.back();
    if (h.found != kNone) {
        const Member m = h.members[h.found];
        Value now;
        if (!parse_part(std::string_view(text).substr(m.begin, m.end - m.begin), now)) return 0;
        if (to && same(now, *to)) return -1;
        if (!is || !same(now, *is)) return 0;
        if (to) { text.replace(m.begin, m.end - m.begin, written(*to, {})); return 1; }
        if (h.found > 0) { const std::size_t from = h.members[h.found - 1].end; text.erase(from, m.end - from); }
        else if (h.members.size() > 1) text.erase(m.start, h.members[1].start - m.start);
        else text.erase(h.open + 1, h.close - h.open - 1);
        return 1;
    }
    if (is) return to ? 0 : -1;
    if (!to) return -1;
    if (last.entry == h.object || (!h.object && !last.entry && last.key != std::to_string(h.members.size()))) return 0;
    // in the layout of its siblings
    std::string gap;
    if (!h.members.empty()) { std::size_t from = h.members.back().start; while (from > 0 && std::string_view(" \t\r\n").find(text[from - 1]) != std::string_view::npos) --from; gap = text.substr(from, h.members.back().start - from); }
    const std::size_t line = gap.rfind('\n');
    std::string member = written(*to, line == std::string::npos ? std::string_view() : std::string_view(gap).substr(line + 1));
    if (h.object) { std::string key; core::json::append_string(key, last.key); member = key + ": " + member; }
    const std::size_t place = h.object ? h.members.size() : std::min(c.at, h.members.size());
    if (h.members.empty()) text.replace(h.open + 1, h.close - h.open - 1, member);
    else if (place == h.members.size()) text.insert(h.members.back().end, "," + gap + member);
    else text.insert(h.members[place].start, member + "," + (gap.empty() ? std::string() : gap));
    return 1;
}
int change_value(Value& doc, const ValueChange& c, bool forward) {
    const std::optional<Value>&is = forward ? c.before : c.after, &to = forward ? c.after : c.before;
    const std::vector<Part> parts = parts_of(c.pointer);
    Value* holder = &doc;
    const auto find = [](Value& in, const Part& p) -> std::size_t {
        if (in.type() == Type::Object) { if (!p.entry) for (std::size_t i = 0; i < in.as_object().size(); ++i) if (in.as_object()[i].first == p.key) return i; return kNone; }
        if (in.type() == Type::Array) for (std::size_t i = 0; i < in.as_array().size(); ++i) if (p.entry ? names(in.as_array()[i], p) : std::to_string(i) == p.key) return i;
        return kNone;
    };
    const auto member = [](Value& in, std::size_t i) -> Value& { return in.type() == Type::Object ? in.as_object()[i].second : in.as_array()[i]; };
    if (parts.empty()) return 0;
    for (std::size_t i = 0; i + 1 < parts.size(); ++i) { const std::size_t at = find(*holder, parts[i]); if (at == kNone) return 0; holder = &member(*holder, at); }
    if (holder->type() != Type::Object && holder->type() != Type::Array) return 0;
    const bool object = holder->type() == Type::Object;
    const Part& last = parts.back();
    const std::size_t at = find(*holder, last);
    if (at != kNone) {
        Value& now = member(*holder, at);
        if (to && same(now, *to)) return -1;
        if (!is || !same(now, *is)) return 0;
        if (to) now = *to;
        else if (object) holder->as_object().erase(holder->as_object().begin() + static_cast<std::ptrdiff_t>(at));
        else holder->as_array().erase(holder->as_array().begin() + static_cast<std::ptrdiff_t>(at));
        return 1;
    }
    if (is) return to ? 0 : -1;
    if (!to) return -1;
    if (last.entry == object) return 0;
    if (object) { holder->as_object().emplace_back(last.key, *to); return 1; }
    Array& list = holder->as_array();
    if (!last.entry && last.key != std::to_string(list.size())) return 0;
    list.insert(list.begin() + static_cast<std::ptrdiff_t>(std::min(c.at, list.size())), *to);
    return 1;
}
}  // namespace

void set_file_fault(std::function<FileFault(std::string_view at)> f) {
    auto next = std::make_shared<const std::function<FileFault(std::string_view)>>(std::move(f));
    const std::lock_guard lock(fault_hook().mutex);
    fault_hook().f.swap(next);
}

std::string ListedNames::other_case(const std::string& full, std::string_view except) {
    const std::string folder = parent_of(full), name = name_of(full);
    auto known = folders_.find(folder);
    if (known == folders_.end()) {
        std::vector<platform::FileInfo> all;
        (void)platform::list_directory(folder, all);
        known = folders_.emplace(folder, std::multimap<std::string, std::string>{}).first;
        for (const platform::FileInfo& f : all) known->second.emplace(folded(f.name), f.name);
    }
    const auto [first, last] = known->second.equal_range(folded(name));
    for (auto e = first; e != last; ++e) if (e->second != name && e->second != except) return e->second;
    return {};
}

std::string ListedNames::as_listed(const std::string& base, std::string_view relative) {
    std::string out, at = base;
    for (std::size_t from = 0; from <= relative.size();) {
        const std::size_t slash = std::min(relative.find('/', from), relative.size());
        std::string part(relative.substr(from, slash - from));
        // its own name where the folder lists it, and where nothing of the name is there
        if (const std::string other = other_case(at + "/" + part); !other.empty()) {
            const auto [first, last] = folders_[at].equal_range(folded(part));
            if (std::none_of(first, last, [&](const auto& e) { return e.second == part; })) part = other;
        } else if (std::ranges::any_of(part, [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
            // one letter can be written in two ways (composed or not), which macOS takes for one name: the folder itself tells
            const auto known = folders_.find(at);  // other_case has read it
            const auto [first, last] = known->second.equal_range(folded(part));
            platform::HeldFolder held;
            std::string why;
            if (std::none_of(first, last, [&](const auto& e) { return e.second == part; }) && platform::is_directory(at + "/" + part) && held.open(at + "/" + part, why))
                for (const auto& [form, name] : known->second)
                    if (std::ranges::any_of(name, [](char c) { return static_cast<unsigned char>(c) >= 0x80; }) && held.same(at + "/" + name)) { part = name; break; }
        }
        out += (out.empty() ? "" : "/") + part;
        at += "/" + part;
        from = slash + 1;
    }
    return out;
}

std::string name_in_other_case(const std::string& full, std::string_view except) { return ListedNames().other_case(full, except); }

bool name_taken(const std::string& full) { return there(full) || !name_in_other_case(full).empty(); }

namespace {
std::string escaped(std::string_view s) {
    std::string out;
    for (const char c : s) switch (c) { case '~': out += "~0"; break; case '/': out += "~1"; break; case '[': out += "~2"; break; case ']': out += "~3"; break; case '=': out += "~4"; break; default: out.push_back(c); }
    return out;
}
}  // namespace
std::string pointer_part(std::string_view key) { return "/" + escaped(key); }
std::string entry_part(std::string_view field, std::string_view value) { return "/[" + escaped(field) + "=" + escaped(value) + "]"; }

// Forward in the order given, back in the opposite one: two entries of a list then find their places again.
void apply_values(Value& doc, std::span<const ValueChange> changes, bool forward, std::vector<std::string>* left) {
    for (std::size_t n = 0; n < changes.size(); ++n) if (const ValueChange& c = changes[forward ? n : changes.size() - 1 - n]; change_value(doc, c, forward) == 0 && left != nullptr) left->push_back(c.pointer);
}
bool apply_values(std::string& text, std::span<const ValueChange> changes, bool forward, std::vector<std::string>* left) {
    Value doc;
    if (!parse_part(std::string_view(text).substr(text.starts_with("\xEF\xBB\xBF") ? 3 : 0), doc)) return false;
    for (std::size_t n = 0; n < changes.size(); ++n) if (const ValueChange& c = changes[forward ? n : changes.size() - 1 - n]; change_text(text, c, forward) == 0 && left != nullptr) left->push_back(c.pointer);
    return true;
}

// ---- the plan ----
void FilePlan::make_folder(std::string path) { steps_.push_back({Step::Kind::Folder, std::move(path), {}, {}, {}, {}}); }
void FilePlan::make_new_folder(std::string path) { steps_.push_back({Step::Kind::NewFolder, std::move(path), {}, {}, {}, {}}); }
void FilePlan::move(std::string from, std::string to) { steps_.push_back({Step::Kind::Move, std::move(from), std::move(to), {}, {}, {}}); }
void FilePlan::write(std::string path, std::string bytes, std::optional<ContentHash> read_as) { steps_.push_back({Step::Kind::Write, std::move(path), {}, std::move(bytes), read_as, {}}); }
void FilePlan::copy(std::string source, std::string path, std::optional<ContentHash> read_as) { steps_.push_back({Step::Kind::Copy, std::move(path), std::move(source), {}, read_as, {}}); }
void FilePlan::change(std::string path, std::vector<ValueChange> values) { steps_.push_back({Step::Kind::Change, std::move(path), {}, {}, {}, std::move(values)}); }
void FilePlan::remove(std::string path, std::optional<ContentHash> read_as) { steps_.push_back({Step::Kind::Remove, std::move(path), {}, {}, read_as, {}}); }
void FilePlan::refuse(std::string path, std::string reason) { refused_.push_back({std::move(path), std::move(reason), false}); }
void FilePlan::with(std::shared_ptr<FileParticipant> participant) { if (participant != nullptr) participants_.push_back(std::move(participant)); }

bool FileResult::changed_since() const noexcept { return !problems.empty() && std::all_of(problems.begin(), problems.end(), [](const FileProblem& p) { return p.changed; }); }
bool FileResult::about_files() const noexcept { return !problems.empty() && std::none_of(problems.begin(), problems.end(), [](const FileProblem& p) { return p.whole; }); }
std::string FileResult::text() const {
    std::string out;
    for (std::size_t i = 0; i < problems.size() && i < 10; ++i) out += (i == 0 ? "" : "\n") + problems[i].path + ": " + problems[i].reason;
    if (problems.size() > 10) out += "\nand " + std::to_string(problems.size() - 10) + " more";
    return out;
}

struct FileTransaction::State {
    static constexpr std::int64_t kJournalVersion = 1;
    static constexpr const char* kKinds[] = {"folder", "move", "write", "remove"};  // as Kind
    enum class Kind : std::uint8_t { Folder, Move, Write, Remove };
    enum class Side : std::uint8_t { Before, After, Other };
    struct Leaf { std::string path; ContentHash hash; std::uint32_t mode = 0; };  // of a removed folder, below it
    struct Step {
        Kind kind = Kind::Folder;
        std::string path, to;
        bool existed = false, folder = false;  // Write: there was a file; Remove: it is a folder
        bool one_file = false;                 // Move: both names are the same file to the volume, as with a letter's case
        ContentHash before, after, prev_after;
        bool has_prev_after = false;
        std::uint32_t mode = 0;
        std::string kept, stash;               // where the content before and after lies in the entry
        std::vector<ValueChange> values;
        std::vector<Leaf> files;
        std::vector<std::string> folders;
        std::string bytes, source;             // the new content until the first run wrote it, or the file that has it
        std::string beside;                    // the full path of its new content, flushed, until it takes the file's place
    };
    FileTransactionHost host;
    KeptStore store;
    std::string id, what, owner;                                        // owner: the process a journal that was read names
    std::vector<Step> steps;
    std::vector<std::shared_ptr<FileParticipant>> participants;
    Value note;  // the plan's, for a recovery
    std::size_t besides = 0;  // participants whose part beside the frame ran in this run
    bool passing = false, replaces = false;  // FilePlan's
    bool trash = false, applied = false, dead = false;                                 // dead: a test ended the process here
    std::uint32_t names = 0;
    mutable Seen seen;
    mutable std::atomic<bool> lost{false};                              // place() met a path that could not be looked at
    std::vector<std::size_t> did;                                       // the steps the open run has made
    std::uint64_t bytes = 0;                                            // what the entry holds
    std::set<std::string> touched;                                      // folders whose entries changed

    explicit State(const FileTransactionHost& h) : host(h), store(h.kept) {}

    // `unseen`: the path could not be looked at now, which says nothing about where it leads.
    bool full(const std::string& path, std::string& out, std::string& error, bool* unseen = nullptr) const {
        platform::PathRefusal why = platform::PathRefusal::None;
        if (host.root != nullptr && resolve_project_file(*host.root, path, out, error, true, &why)) return true;
        if (unseen != nullptr) *unseen = why == platform::PathRefusal::Unexaminable || why == platform::PathRefusal::RootUnresolved;
        if (error.empty()) error = "is outside the project";
        return false;
    }
    std::string place(const std::string& path) const {
        std::string out, error;
        bool unseen = false;
        if (full(path, out, error, &unseen)) return out;
        if (unseen) lost = true;
        return {};
    }
    // Whether a path of the step is refused.
    bool bad(const Step& step, std::string& path, std::string& why, bool& unseen) const {
        for (const std::string& rel : {step.path, step.to, step.kind == Kind::Write ? origin(step.path) : std::string()}) {
            if (rel.empty()) continue;
            if (std::string at; !full(rel, at, why, &unseen)) { path = rel; return true; }
        }
        return false;
    }
    std::string in_entry(std::string_view name) const { return platform::join(store.path(id), name); }
    // files/<path>; a later state of the same file gets a number in front
    std::string new_name(const char* folder, const std::string& path) {
        if (passing) return std::string(folder) + "/" + std::to_string(++names);  // one folder to flush, and nobody looks for it by name
        std::string name = std::string(folder) + "/" + path;
        while (there(in_entry(name))) name = std::string(folder) + "/" + std::to_string(++names) + "/" + path;
        return name;
    }

    // Where a path after the moves was before them.
    std::string origin(const std::string& path) const {
        for (const Step& s : steps) if (s.kind == Kind::Move && within(path, s.to)) return s.path + path.substr(s.to.size());
        return path;
    }
    std::string file_at(const Step& s) const {
        const std::string now = place(s.path);
        if (there(now)) return now;
        const std::string was = place(origin(s.path));
        return there(was) ? was : now;
    }
    static bool case_only(const Step& s) { return s.one_file; }
    static bool listed(const std::string& path) {
        std::vector<platform::FileInfo> all;
        return platform::list_directory(parent_of(path), all) && std::any_of(all.begin(), all.end(), [&](const platform::FileInfo& f) { return f.name == name_of(path); });
    }
    Side side(const Step& s) const {
        switch (s.kind) {
            case Kind::Folder: return platform::is_directory(place(s.path)) ? Side::After : Side::Before;
            case Kind::Move: {
                const std::string from = place(s.path), to = place(s.to);
                const bool was = case_only(s) ? listed(from) : there(from), is = case_only(s) ? listed(to) : there(to);
                return was == is ? Side::Other : was ? Side::Before : Side::After;
            }
            case Kind::Write: {
                const std::string at = file_at(s);
                ContentHash h;
                if (!there(at)) return s.existed ? Side::Other : Side::Before;
                if (!seen.hash(at, h)) return Side::Other;
                return (h == s.after || (s.has_prev_after && h == s.prev_after)) ? Side::After : s.existed && h == s.before ? Side::Before : Side::Other;
            }
            case Kind::Remove: {
                const std::string at = place(s.path);
                if (!there(at)) return Side::After;
                Step now = s;
                std::string error;
                if (!read_tree(now, error) || now.folder != s.folder || now.folders != s.folders || now.files.size() != s.files.size()) return Side::Other;
                for (std::size_t i = 0; i < s.files.size(); ++i) if (now.files[i].path != s.files[i].path || now.files[i].hash != s.files[i].hash) return Side::Other;
                return Side::Before;
            }
        }
        return Side::Other;
    }
    // The files and folders of what a Remove names, with their hashes.
    bool read_tree(Step& s, std::string& error) const {
        s.files.clear();
        s.folders.clear();
        const std::string top = place(s.path);
        s.folder = platform::is_directory(top);
        const std::function<bool(const std::string&)> walk = [&](const std::string& rel) {
            const std::string at = rel.empty() ? top : platform::join(top, rel);
            if (platform::is_link(at) && !(replaces && rel.empty())) { error = (rel.empty() ? s.path : s.path + "/" + rel) + " is a link"; return false; }
            if (!platform::is_directory(at)) {
                Leaf leaf{rel, {}, platform::file_mode(at)};
                if (!replaces && !platform::writable(at)) { error = (rel.empty() ? s.path : s.path + "/" + rel) + " is read-only"; return false; }
                if (!seen.hash(at, leaf.hash)) { error = (rel.empty() ? s.path : s.path + "/" + rel) + " cannot be read"; return false; }
                s.files.push_back(std::move(leaf));
                return true;
            }
            if (!rel.empty()) s.folders.push_back(rel);
            std::vector<platform::FileInfo> all;
            if (!platform::list_directory(at, all)) { error = s.path + "/" + rel + " cannot be read"; return false; }
            return std::all_of(all.begin(), all.end(), [&](const platform::FileInfo& f) { return walk(rel.empty() ? f.name : rel + "/" + f.name); });
        };
        return walk({});
    }
    std::string leaf_path(const Step& s, const Leaf& leaf) const { return leaf.path.empty() ? s.path : s.path + "/" + leaf.path; }

    // What the step replaces gets its names in the entry, then the copies are made together.
    void name_kept(Step& s) { if ((s.kind == Kind::Write && s.existed) || s.kind == Kind::Remove) s.kept = new_name("files", s.kind == Kind::Write ? origin(s.path) : s.path); }
    struct Copy { std::string from, to; ContentHash hash; const std::string* path; };
    void list_kept(const Step& s, std::vector<Copy>& out) const {
        if (s.kind == Kind::Write && s.existed) out.push_back({file_at(s), in_entry(s.kept), s.before, &s.path});
        if (s.kind == Kind::Remove) for (const Leaf& f : s.files) out.push_back({place(leaf_path(s, f)), in_entry(f.path.empty() ? s.kept : s.kept + "/" + f.path), f.hash, &s.path});
    }
    bool make(const std::vector<Copy>& copies, std::string& path, std::string& error) const {
        std::atomic<std::size_t> failed{copies.size()}, done{0};
        each(copies.size(), [&](std::size_t i) {
            if (failed.load() != copies.size() || (host.cancelled && host.cancelled())) { std::size_t none = copies.size(); (void)failed.compare_exchange_strong(none, i); return; }
            if (!seen.copy(copies[i].from, copies[i].to, copies[i].hash)) { std::size_t none = copies.size(); (void)failed.compare_exchange_strong(none, i); }
            tell("Keeping what is replaced", done.fetch_add(1) + 1, copies.size());
        }, true);
        if (failed.load() == copies.size()) return true;
        path = *copies[failed.load()].path;
        error = host.cancelled && host.cancelled() ? "cancelled, nothing was changed" : "cannot be kept in " + store.path(id) + ", so nothing was changed";
        return false;
    }
    bool keep(Step& s, std::string& error) {
        std::vector<Copy> copies;
        std::string path;
        name_kept(s);
        list_kept(s, copies);
        return make(copies, path, error);
    }
    void tell(std::string_view stage, std::size_t done, std::size_t of) const { if (host.progress) host.progress(stage, done, of); }
    // The contents the checks ask for, read together before they ask one by one.
    void read_ahead(const std::vector<std::string>& files) const {
        std::atomic<std::size_t> done{0};
        each(files.size(), [&](std::size_t i) { if (ContentHash h; !(host.cancelled && host.cancelled()) && platform::is_regular_file(files[i])) (void)seen.hash(files[i], h); tell("Comparing files", done.fetch_add(1) + 1, files.size()); });
    }
    bool put(const std::string& at, const std::string& from, const ContentHash& hash, std::uint32_t mode, std::string& error) const { return put_from(at, in_entry(from), hash, mode, error); }
    bool put_from(const std::string& at, const std::string& from, const ContentHash& hash, std::uint32_t mode, std::string& error) const {
        const std::string beside = platform::temp_sibling(at);
        if (!seen.copy(from, beside, hash)) { error = "cannot be written from " + from; return false; }
        if (mode == 0) mode = platform::file_mode(from);
        if (platform::replace_flushed_file(beside, at)) { if (mode != 0) (void)platform::set_file_mode(at, mode); seen.moved(beside, at, hash); return true; }
        error = "cannot be written";
        return false;
    }
    static bool brings_bytes(const Step& s) { return s.kind == Kind::Write && s.stash.empty() && s.source.empty() && (s.values.empty() || !s.bytes.empty()); }
    std::string beside_of(const Step& s) const { return file_at(s) + ".tmp-" + id; }
    // The new contents, whole and flushed beside their places before the first one takes its place: a power cut finds no torn file.
    // Every file that cannot be written is named, so a person can leave all of them out at once.
    [[nodiscard]] bool write_beside(const std::set<std::size_t>& skip, std::vector<FileProblem>& problems) {
        std::vector<Step*> all;
        for (std::size_t i = 0; i < steps.size(); ++i) if (!skip.contains(i) && brings_bytes(steps[i]) && side(steps[i]) == Side::Before) all.push_back(&steps[i]);
        std::vector<std::uint8_t> failed(all.size(), 0);
        for (std::size_t i = 0; i < all.size(); ++i) {
            const FileFault f = fault("content " + all[i]->path);
            if (f == FileFault::Crash) { die(); problems.push_back({all[i]->path, "the process ended here", false}); return false; }
            failed[i] = f == FileFault::Fail ? 1 : 0;
        }
        std::atomic<std::size_t> done{0};
        each(all.size(), [&](std::size_t i) {
            Step& s = *all[i];
            if (failed[i] != 0 || (host.cancelled && host.cancelled())) return;
            const std::string to = beside_of(s);
            if (platform::write_text(to, s.bytes)) { s.beside = to; if (s.existed && s.mode != 0) (void)platform::set_file_mode(to, s.mode); }
            else failed[i] = 1;
            tell("Writing files", done.fetch_add(1) + 1, all.size());
        }, true);
        for (std::size_t i = 0; i < all.size(); ++i) if (failed[i] != 0) problems.push_back({all[i]->path, "cannot be written", false});
        return problems.empty();
    }
    void drop_beside() { for (Step& s : steps) if (!s.beside.empty()) { (void)platform::remove_file(s.beside); s.beside.clear(); } }
    bool merge(const Step& s, const std::string& at, bool forward, std::vector<std::string>& left, std::string& error) {
        std::string text;
        std::vector<std::string> stay;
        Value want, got;
        if (!platform::read_text(at, text) || !parse_part(platform::without_utf8_bom(text), want)) { error = "is no JSON any more"; return false; }
        const ContentHash now = core::content_hash(text);
        if (!apply_values(text, s.values, forward, &stay)) { error = "is no JSON any more"; return false; }
        apply_values(want, s.values, forward);
        if (!parse_part(platform::without_utf8_bom(text), got) || !same(want, got)) { error = "could not take its values without changing more"; return false; }
        if (!seen.copy(at, in_entry(new_name("edited", s.path)), now)) { error = "cannot be kept before its values change"; return false; }
        const std::uint32_t mode = platform::file_mode(at);
        if (!platform::write_text(at, text)) { error = "cannot be written"; return false; }
        if (mode != 0) (void)platform::set_file_mode(at, mode);
        for (const std::string& p : stay) left.push_back(s.path + " " + p);
        return true;
    }
    static std::string title(const Step& s) {
        switch (s.kind) {
            case Kind::Folder: return "folder " + s.path;
            case Kind::Move: return "move " + s.path + " -> " + s.to;
            case Kind::Write: return "write " + s.path;
            case Kind::Remove: return "remove " + s.path;
        }
        return {};
    }
    static bool rename_to(const Step& s, const std::string& from, const std::string& to, std::string& error) { return case_only(s) ? platform::rename(from, to, &error) : platform::rename_new(from, to, nullptr, &error); }

    // Removes what was kept and nothing else: a file that came into the folder since stays, and the step with it.
    bool remove_kept(const Step& s, const std::string& at, std::string& error) const {
        for (const Leaf& f : s.files) if (const std::string file = f.path.empty() ? at : platform::join(at, f.path); !platform::remove_file(file)) { error = (f.path.empty() ? s.path : f.path) + " cannot be removed"; return false; }
        if (!s.folder) return true;
        for (auto f = s.folders.rbegin(); f != s.folders.rend(); ++f) if (!platform::remove_empty_directory(platform::join(at, *f))) { error = *f + " holds something new"; return false; }
        if (platform::remove_empty_directory(at)) return true;
        error = "holds something new";
        return false;
    }

    // Both directions work from whatever state a step is in, so a run that stopped half way is brought back the same way.
    bool forward(Step& s, std::vector<std::string>& left, std::string& error) {
        const Side now = side(s);
        if (now == Side::After) return true;
        switch (s.kind) {
            case Kind::Folder: if (platform::create_directories(place(s.path))) return true; error = "cannot be made"; return false;
            case Kind::Move: if (now == Side::Before) return rename_to(s, place(s.path), place(s.to), error); error = "cannot go to " + s.to; return false;
            case Kind::Write: {
                const std::string at = file_at(s);
                if (now == Side::Other) { if (!s.values.empty() && there(at)) return merge(s, at, true, left, error); error = "was edited in the meantime"; return false; }
                if (!s.stash.empty()) return put(at, s.stash, s.after, s.mode, error);
                if (!s.source.empty()) return put_from(at, s.source, s.after, s.existed ? s.mode : 0, error);
                if (!s.values.empty() && s.bytes.empty()) return merge(s, at, true, left, error);  // an undo between later edits kept no whole content
#if defined(_WIN32)
                // as write_text places a file: over one that another program has open as well, which a plain rename refuses
                if (!s.beside.empty()) { if (!platform::replace_flushed_file(s.beside, at)) { error = "cannot be replaced: another program may have it open"; return false; } s.beside.clear(); return true; }
#else
                if (!s.beside.empty()) { if (!platform::rename(s.beside, at, &error)) return false; s.beside.clear(); return true; }
#endif
                if (!platform::write_text(at, s.bytes)) { error = "cannot be written"; return false; }
                if (s.existed && s.mode != 0) (void)platform::set_file_mode(at, s.mode);
                return true;
            }
            case Kind::Remove: {
                const std::string at = place(s.path);
                if (now == Side::Other) { error = "was edited in the meantime"; return false; }
                if (trash) { if (!host.trash || !host.trash(at, error)) { if (error.empty()) error = "the trash refused it"; return false; } }
                else if (!remove_kept(s, at, error)) return false;
                if (!there(at)) return true;
                error = "is still there";
                return false;
            }
        }
        return false;
    }
    bool back(Step& s, std::vector<std::string>& left, std::string& error) {
        const Side now = side(s);
        if (now == Side::Before) return true;
        switch (s.kind) {
            case Kind::Folder: if (!platform::remove_empty_directory(place(s.path))) left.push_back(s.path); return true;  // it holds something newer
            case Kind::Move: if (now == Side::After) return rename_to(s, place(s.to), place(s.path), error); error = "cannot come back from " + s.to; return false;
            case Kind::Write: {
                const std::string at = file_at(s);
                if (now == Side::Other && there(at)) { if (!s.values.empty()) return merge(s, at, false, left, error); error = "was edited in the meantime"; return false; }
                if (s.existed) return put(at, s.kept, s.before, s.mode, error);
                if (platform::remove_file(at)) return true;
                error = "cannot be removed";
                return false;
            }
            case Kind::Remove: {
                // a removal that failed half way has left some of it
                const std::string top = place(s.path);
                if (s.folder && !platform::create_directories(top)) { error = "cannot be made"; return false; }
                for (const std::string& f : s.folders) if (!platform::create_directories(platform::join(top, f))) { error = f + " cannot be made"; return false; }
                for (const Leaf& f : s.files) {
                    const std::string at = f.path.empty() ? top : platform::join(top, f.path);
                    ContentHash h;
                    if (there(at)) { if (seen.hash(at, h) && h == f.hash) continue; error = f.path + " exists again with other content"; return false; }
                    if (!put(at, f.path.empty() ? s.kept : s.kept + "/" + f.path, f.hash, f.mode, error)) return false;
                }
                return true;
            }
        }
        return false;
    }

    // Whether waiting is no help: somebody edited or deleted the file, or put another one there.
    bool newer(const Step& s) const {
        ContentHash h;
        if (s.kind == Kind::Write) { const std::string at = file_at(s); return there(at) ? s.values.empty() && seen.hash(at, h) && h != s.after && !(s.has_prev_after && h == s.prev_after) && !(s.existed && h == s.before) : s.existed; }
        if (s.kind == Kind::Remove && !s.folder && s.files.size() == 1) { const std::string at = place(s.path); return there(at) && seen.hash(at, h) && h != s.files.front().hash; }
        return false;
    }

    // ---- the journal ----
    [[nodiscard]] bool stage(const char* name) { const FileFault f = fault(name); if (f == FileFault::Crash) die(); return f == FileFault::None; }
    void die() { dead = true; KeptStore::forget_process(); }
    [[nodiscard]] bool write_journal(const char* state) {
        Array list;
        for (const Step& s : steps) {
            Object o{{"kind", Value(kKinds[static_cast<std::size_t>(s.kind)])}, {"path", Value(s.path)}, {"to", Value(s.to)}, {"existed", Value(s.existed)}, {"one_file", Value(s.one_file)}, {"folder", Value(s.folder)}, {"before", Value(hex(s.before))}, {"after", Value(hex(s.after))},
                     {"mode", Value(static_cast<std::int64_t>(s.mode))}, {"kept", Value(s.kept)}, {"stash", Value(s.stash)}};
            if (s.has_prev_after) o.emplace_back("prev_after", Value(hex(s.prev_after)));
            Array values, files, folders;
            for (const ValueChange& v : s.values) {
                Object c{{"pointer", Value(v.pointer)}, {"at", Value(static_cast<std::int64_t>(v.at))}};
                if (v.before) c.emplace_back("before", *v.before);
                if (v.after) c.emplace_back("after", *v.after);
                values.emplace_back(Value(std::move(c)));
            }
            for (const Leaf& f : s.files) files.emplace_back(Value(Object{{"path", Value(f.path)}, {"hash", Value(hex(f.hash))}, {"mode", Value(static_cast<std::int64_t>(f.mode))}}));
            for (const std::string& f : s.folders) folders.emplace_back(f);
            o.emplace_back("values", Value(std::move(values)));
            o.emplace_back("files", Value(std::move(files)));
            o.emplace_back("folders", Value(std::move(folders)));
            list.emplace_back(Value(std::move(o)));
        }
        const std::string file = in_entry("journal.json");
        // on the medium with everything before it, so a power cut never leaves a change without its way back
        return stage("journal") && platform::write_text(file, core::json::write(Value(Object{{"version", Value(kJournalVersion)}, {"state", Value(state)}, {"owner", Value(store.owner())}, {"note", note}, {"steps", Value(std::move(list))}}))) && platform::sync_directory(store.path(id)) && platform::sync_file(file);
    }
    // The entry's folders, then its folder in the store: what is kept can be found after a power cut.
    [[nodiscard]] bool flush_entry() {
        if (!stage("flush")) return false;
        const std::function<bool(const std::string&)> walk = [&](const std::string& folder) {
            std::vector<platform::FileInfo> all;
            if (!platform::list_directory(folder, all)) return false;
            return std::all_of(all.begin(), all.end(), [&](const platform::FileInfo& f) { return !f.directory || walk(platform::join(folder, f.name)); }) && platform::sync_directory(folder);
        };
        return walk(store.path(id)) && platform::sync_directory(store.folder());
    }
    // The volume has room for what a run writes; a kept copy takes none where the volume clones.
    void room(std::uint64_t copies, std::uint64_t writes, std::vector<FileProblem>& problems) const {
        std::string at = host.kept;
        while (!at.empty() && !platform::is_directory(at)) at = parent_of(at);
        const std::string root = host.root->resolved();
        const std::uint64_t need = (platform::clones_files(at) && platform::clones_files(root) ? 0 : copies) + writes;
        std::uint64_t free = 0, beside = 0;
        if (!platform::free_disk_bytes(root, free)) return;
        if (platform::free_disk_bytes(at, beside)) free = std::min(free, beside);
        if (fault("space") == FileFault::None && need < free) return;
        problems.push_back({what, "needs " + std::to_string(need / 1000000 + 1) + " MB free, " + std::to_string(free / 1000000) + " MB are; the undo steps of open projects keep " + std::to_string(store.held_bytes() / 1000000) + " MB in " + host.kept, false});
    }
    // For readers in other processes (scene::file_step_now): who holds the lock, the step's number, the last step of another process, the title.
    void note_step(platform::FileLock& lock) {
        static std::atomic<std::uint64_t> steps_begun{0};
        const std::string at = platform::join(host.kept, "running.lock"), here = std::to_string(platform::current_process_id());
        std::string last, elsewhere;
        (void)platform::FileLock::read_note(at, last);
        const std::size_t first = last.find('\n'), second = first != std::string::npos ? last.find('\n', first + 1) : first;
        if (second != std::string::npos) elsewhere = last.substr(0, first) != here ? last.substr(0, first) + "-" + last.substr(first + 1, second - first - 1) : last.substr(second + 1, last.find('\n', second + 1) - second - 1);
        (void)lock.write_note(here + "\n" + std::to_string(platform::wall_ns()) + "." + std::to_string(++steps_begun) + "\n" + elsewhere + "\n" + what);
    }
    [[nodiscard]] bool lock_project(platform::FileLock& lock, std::vector<FileProblem>& problems) {
        (void)platform::create_directories(host.kept);
        for (int wait = 0; wait < 100; ++wait) {
            if (bool busy = false; lock.acquire(platform::join(host.kept, "running.lock"), &busy)) { note_step(lock); return true; } else if (!busy || !stage("lock busy")) break;
            platform::sleep_ns(20'000'000);
        }
        problems.push_back({what, platform::exists(platform::join(host.kept, "running.lock")) ? "another editor or command changes files of this project at this moment" : "the lock " + platform::join(host.kept, "running.lock") + " cannot be made", false});
        return false;
    }
    // False for a journal that is broken or from a version this engine does not know; `unread` says why the content did not come at all.
    bool read_journal(std::string& state, bool* foreign = nullptr, std::string* unread = nullptr) {
        std::string text;
        Value v;
        core::json::ParseError error;
        if (const std::string at = in_entry("journal.json"); !platform::read_text(at, text)) { if (unread != nullptr) *unread = platform::read_failure(at); return false; }
        if (!core::json::parse(text, v, error)) return false;
        const Value *at = v.find("state"), *list = v.find("steps");
        const Value *version = v.find("version"), *by = v.find("owner");
        if (at == nullptr || list == nullptr || list->type() != Type::Array || version == nullptr || !version->is_number() || version->as_int() != kJournalVersion) { if (foreign != nullptr) *foreign = version != nullptr; return false; }
        state = at->as_string();
        owner = by != nullptr && by->type() == Type::String ? by->as_string() : std::string();
        if (const Value* kept = v.find("note"); kept != nullptr) note = *kept;
        for (const Value& x : list->as_array()) {
            const auto str = [&](const Value& o, const char* key) { const Value* p = o.find(key); return p != nullptr && p->type() == Type::String ? p->as_string() : std::string(); };
            const auto num = [&](const Value& o, const char* key) { const Value* p = o.find(key); return p != nullptr && p->is_number() ? p->as_int() : 0; };
            const auto yes = [&](const char* key) { const Value* p = x.find(key); return p != nullptr && p->type() == Type::Bool && p->as_bool(); };
            Step s;
            const auto kind = std::find(std::begin(kKinds), std::end(kKinds), str(x, "kind"));
            if (kind == std::end(kKinds)) { if (foreign != nullptr) *foreign = true; return false; }
            s.kind = static_cast<Kind>(kind - std::begin(kKinds));
            s.path = str(x, "path");
            s.to = str(x, "to");
            s.existed = yes("existed");
            s.one_file = yes("one_file");
            s.folder = yes("folder");
            s.before = unhex(str(x, "before"));
            s.after = unhex(str(x, "after"));
            if (const std::string pa = str(x, "prev_after"); !pa.empty()) { s.prev_after = unhex(pa); s.has_prev_after = true; }
            s.mode = static_cast<std::uint32_t>(num(x, "mode"));
            s.kept = str(x, "kept");
            s.stash = str(x, "stash");
            if (const Value* l = x.find("values"); l != nullptr) for (const Value& c : l->as_array()) {
                const auto value_of = [&](const char* key) { const Value* p = c.find(key); return p != nullptr ? std::optional<Value>(*p) : std::nullopt; };
                s.values.push_back({str(c, "pointer"), value_of("before"), value_of("after"), static_cast<std::size_t>(num(c, "at"))});
            }
            if (const Value* l = x.find("files"); l != nullptr) for (const Value& f : l->as_array()) s.files.push_back({str(f, "path"), unhex(str(f, "hash")), static_cast<std::uint32_t>(num(f, "mode"))});
            if (const Value* l = x.find("folders"); l != nullptr) for (const Value& f : l->as_array()) s.folders.push_back(f.as_string());
            steps.push_back(std::move(s));
        }
        return true;
    }

    // One direction over all steps that are not in `skip`, first the files, then the states in memory. A failure in either half brings
    // back what the run did.
    bool run_files(bool ahead, const std::set<std::size_t>& skip, FileResult& result) {
        const auto problem = [&](const std::string& path, std::string reason) { result.problems.push_back({path, std::move(reason), false}); };
        did.clear();
        if (!store.mark(id, KeptStore::Mark::Open) || !flush_entry() || !write_journal(ahead ? "applying" : "undoing")) { if (!dead) close_journal(ahead ? "undone" : "done"); problem(what, "the journal cannot be written in " + store.path(id)); return false; }
        (void)platform::remove_file(platform::join(platform::join(store.folder(), "stuck"), id));  // it runs again: a kill takes it back as any other
        bool ok = true, beside = !ahead;
        // a save goes on past a file that cannot be changed, so the person hears of all of them; then everything goes back
        for (std::size_t n = 0; n < steps.size() && (ok || (passing && ahead)); ++n) {
            const std::size_t i = ahead ? n : steps.size() - 1 - n;
            if (skip.contains(i)) continue;
            if (!beside && brings_bytes(steps[i])) {  // the folders and moves before it are made
                beside = true;
                const FileFault f = fault("contents");
                if (f == FileFault::Crash) { die(); problem(what, "the process ended here"); return false; }
                if (f == FileFault::Fail) { ok = false; problem(what, "a test stopped it"); break; }
                if (!write_beside(skip, result.problems)) { if (dead) return false; ok = false; break; }
            }
            const FileFault f = fault((ahead ? "" : "undo ") + title(steps[i]));
            if (f == FileFault::Crash) { die(); problem(steps[i].path, "the process ended here"); return false; }
            if (host.cancelled && host.cancelled()) { ok = false; problem(what, "cancelled, every file is back as it was"); break; }
            const Side start = side(steps[i]);
            for (const std::string* t : {&steps[i].path, &steps[i].to}) if (!t->empty()) touched.insert(parent_of(place(*t)));
            std::string error = "a test stopped it";
            const bool made = f == FileFault::None && (ahead ? forward(steps[i], result.left, error) : back(steps[i], result.left, error));
            if (made || side(steps[i]) != start) did.push_back(i);
            if (!made) { ok = false; problem(steps[i].path, error); }
            tell(ahead ? "Changing files" : "Taking files back", n + 1, steps.size());
        }
        if (!sync_touched() && ok) { ok = false; problem(what, "its folders cannot be flushed to the disk"); }
        if (!ok) take_back(ahead, result);
        return ok;
    }
    // The participants' parts beside the frame, on the thread of the files, after them.
    bool run_beside(bool ahead, FileResult& result) {
        for (besides = 0; besides < participants.size(); ++besides) {
            std::string error = "a test stopped it";
            if (fault((ahead ? "beside " : "undo beside ") + std::to_string(besides)) == FileFault::None && participants[besides]->turn_beside(ahead, error)) continue;
            result.problems.push_back({what, error, false});
            take_back(ahead, result);  // the files first: a state may read them
            unturn_beside(ahead, result);
            return false;
        }
        return true;
    }
    void unturn_beside(bool ahead, FileResult& result) {
        while (besides-- > 0) if (std::string error; !participants[besides]->turn_beside(!ahead, error)) result.problems.push_back({what, "its state could not be put back: " + error, false});
        besides = 0;
    }
    std::size_t turned = 0;  // participants whose state in memory followed the files
    bool turn_states(bool ahead, OnChange on_change, FileResult& result) {
        for (turned = 0; turned < participants.size(); ++turned) {
            std::string error = "a test stopped it";
            if (fault((ahead ? "state " : "undo state ") + std::to_string(turned)) == FileFault::None && participants[turned]->turn(ahead, on_change, error)) continue;
            result.problems.push_back({what, error, false});
            return false;
        }
        return true;
    }
    // On any thread: the journal says the step stands, or a passing step's mark goes.
    bool write_end(bool ahead, FileResult& result) {
        const auto problem = [&](const std::string& path, std::string reason) { result.problems.push_back({path, std::move(reason), false}); };
        bool ok = true;
        if (!passing && !write_journal(ahead ? "done" : "undone")) {
            if (dead) { problem(what, "the process ended here"); return false; }
            ok = false;
            problem(what, "the journal cannot be written");
        }
        if (passing) {
            if (const FileFault f = fault("end"); f == FileFault::Crash) { die(); problem(what, "the process ended here"); return false; }
            // while its mark may stand, a later start would take the step back
            Patience patience;
            if (ok = patience(what, [&] { return store.unmark(id); }, [&] { return !platform::is_directory(store.folder()); }); !ok) problem(what, "its end cannot be written in " + store.folder());
        }
        if (!ok) return false;
        if (passing) { store.release(id); drop_entry(); } else { store.unmark(id); store.describe(id, what, bytes); }
        return true;
    }
    bool end_states(bool ahead, OnChange on_change, bool written, FileResult& result) {
        if (dead) return false;
        if (!written) {
            take_back(ahead, result);  // the files first: a state may read them
            while (turned > 0) { --turned; if (std::string error; !participants[turned]->turn(!ahead, on_change, error)) result.problems.push_back({what, "its state in memory could not be put back: " + error, false}); }
            unturn_beside(ahead, result);
            return false;
        }
        if (passing) id.clear();
        applied = ahead;
        besides = 0;
        did.clear();  // the run is over: absorb asks for it
        return true;
    }
    bool sync_touched() {
        const std::vector<std::string> all(touched.begin(), touched.end());
        std::atomic<bool> ok{true};
        each(all.size(), [&](std::size_t i) { if (platform::is_directory(all[i]) && !platform::sync_directory(all[i])) ok = false; }, true);
        touched.clear();
        return ok;
    }
    // The end of a run that changed nothing in the end. A disk too full for it must not leave a journal that says the run is still open:
    // a later start would take back what a repetition of the step has done since.
    void close_journal(const char* state) {
        const bool written = write_journal(state);
        if (dead) return;
        if (std::string_view(state) == "stuck") { set_aside("journal.stuck.json"); return; }
        if (!written) (void)platform::remove_file(in_entry("journal.json"));
        store.unmark(id);
    }
    // What could not go back is never tried again: its files may hold newer work by then. The entry stays for a person, its journal under a name no engine runs.
    // Without the mark (the disk is gone) the step stays open, and the next one settles it first.
    void set_aside(const char* name) const {
        if (!store.mark(id, KeptStore::Mark::Stuck)) return;
        (void)platform::rename(in_entry("journal.json"), in_entry(name));
        (void)platform::sync_directory(store.path(id));
        (void)platform::remove_file(platform::join(platform::join(store.folder(), "open"), id));
    }
    static std::vector<Recovered> take_back_open(State& guard, bool all);
    // Under the project's lock, before a run looks at any file.
    [[nodiscard]] bool settle_open(std::vector<FileProblem>& problems) {
        if (!store.left_open()) return true;
        for (const Recovered& r : take_back_open(*this, true)) core::emit(r.result.ok ? core::Severity::Warning : core::Severity::Error, "files", text(r));
        if (!store.left_open()) return true;
        problems.push_back({what, "an earlier step was cut short and cannot be taken back yet: see that " + store.folder() + " can be read and written, then try again", false});
        return false;  // it would be taken back later, over what this run writes
    }
    void take_back(bool ahead, FileResult& result) {
        result.left.clear();
        drop_beside();
        std::vector<std::string> ignored;
        bool stuck = false;
        for (const std::size_t i : did) for (const std::string* t : {&steps[i].path, &steps[i].to}) if (!t->empty()) touched.insert(parent_of(place(*t)));
        Patience patience;
        for (auto i = did.rbegin(); i != did.rend(); ++i)
            if (std::string error; !patience(steps[*i].path, [&] { error.clear(); return ahead ? back(steps[*i], ignored, error) : forward(steps[*i], ignored, error); }, [&] { return newer(steps[*i]); })) { stuck = true; result.problems.push_back({steps[*i].path, "could not be put back: " + error + "; its kept copy is in " + store.path(id), false}); }
        did.clear();
        sync_touched();
        close_journal(stuck ? "stuck" : ahead ? "undone" : "done");
        if (passing && !stuck) { drop_entry(); return; }
        store.describe(id, stuck ? what + " (not restored whole)" : what, bytes);
    }
    bool build(const FilePlan& plan, std::vector<FileProblem>& problems);
    // The host's and the participants' refusals; a later edit a participant names passes when the caller chose what happens to it.
    void ask(bool ahead, OnChange on_change, std::vector<FileProblem>& problems) const {
        if (host.refusal) if (std::string reason = host.refusal(); !reason.empty()) { problems.push_back({what, std::move(reason), false}); return; }
        for (const auto& x : participants) if (std::optional<FileProblem> no = x->refuse(ahead); no && (!no->changed || on_change == OnChange::Refuse)) problems.push_back(std::move(*no));
    }
    void drop_entry() const { (void)platform::remove_directory(store.path(id)); }  // before its journal stands, nothing needs it
    bool start(platform::FileLock& lock, FilePlan& plan, FileResult& result);                  // checks, keeps, runs the files
    bool turn(platform::FileLock& lock, bool ahead, OnChange on_change, FileResult& r);              // the same for an undo or a redo
};

// The plan's steps in their order, each checked against the others and the disk.
bool FileTransaction::State::build(const FilePlan& plan, std::vector<FileProblem>& problems) {
    using Want = FilePlan::Step::Kind;
    problems = plan.refused_;
    what = plan.what;
    note = plan.note;
    trash = plan.trash;
    passing = plan.passing;
    replaces = plan.replaces;
    participants = plan.participants_;
    if (host.root == nullptr) { problems.push_back({what, "no project is open", false}); return false; }
    if (trash && !host.trash) problems.push_back({what, "needs a trash, and this system has none", false});
    const auto problem = [&](const std::string& path, std::string reason) { problems.push_back({path, std::move(reason), false}); };
    std::vector<FilePlan::Step> wanted = plan.steps_;
    std::erase_if(wanted, [&](const FilePlan::Step& s) {
        for (const std::string* p : {&s.path, &s.to}) {
            if (p == &s.to && s.kind != Want::Move) continue;
            std::string at, error;
            if (p->empty() || !full(*p, at, error)) { problem(*p, error.empty() ? "names no file" : error); return true; }
        }
        return false;
    });
    {
        std::vector<std::string> files;
        for (const FilePlan::Step& w : wanted) { if (w.kind == Want::Write || w.kind == Want::Copy) if (std::string now = place(w.path); there(now)) files.push_back(std::move(now)); if (w.kind == Want::Copy) files.push_back(w.to); }
        read_ahead(files);
    }
    ListedNames names_listed;
    const auto other_case = [&](const std::string& full, std::string_view except = {}) { return names_listed.other_case(full, except); };
    std::set<std::string> targets;  // folded: two of them are one file on most volumes
    const auto target = [&](const std::string& path) { if (targets.insert(folded(path)).second) return true; problem(path, "two steps end at this place"); return false; };
    const auto folder_takes = [&](const std::string& path) {
        std::string up = parent_of(path);
        while (!up.empty() && !there(place(origin(up)))) up = parent_of(up);
        const std::string at = up.empty() ? host.root->resolved() : place(origin(up));
        if (!platform::is_directory(at)) problem(path, up + " is a file"); else if (!platform::writable(at)) problem(path, "its folder takes no files");
    };
    for (const FilePlan::Step& w : wanted) {
        if (w.kind != Want::Move) continue;
        Step s;
        s.kind = Kind::Move;
        s.path = w.path;
        s.to = w.to;
        const std::string from = place(w.path), to = place(w.to);
        if (!there(from)) { problem(w.path, "does not exist"); continue; }
        if (w.path == w.to || inside(w.to, w.path)) { problem(w.path, "cannot move into itself"); continue; }
        for (const FilePlan::Step& o : wanted) if (&o != &w && (o.kind == Want::Move || o.kind == Want::Remove) && within(w.path, o.path)) problem(w.path, "is moved or removed twice");
        for (const FilePlan::Step& o : wanted) if (&o != &w && o.kind == Want::Move && inside(w.to, o.path)) problem(w.path, "goes into " + o.path + ", which moves itself");
        for (const FilePlan::Step& o : wanted) if (o.kind == Want::Remove && inside(o.path, w.path)) problem(o.path, "is removed from " + w.path + ", which moves");
        if (there(to)) {
            platform::FileIdentity a, b;
            if (!platform::file_identity(from, a) || !platform::file_identity(to, b) || a.volume != b.volume || a.file != b.file || listed(from) == listed(to)) { problem(w.to, "already exists"); continue; }
            s.one_file = true;
        } else if (const std::string other = other_case(to, parent_of(from) == parent_of(to) ? name_of(from) : std::string()); !other.empty()) {
            problem(w.to, "already exists as " + other);
            continue;
        }
        if (!platform::writable(parent_of(from))) problem(w.path, "its folder cannot be changed");
        if (target(w.to)) steps.push_back(std::move(s));
    }
    for (const Step& s : std::vector<Step>(steps)) folder_takes(s.to);
    std::vector<Step> writes, removes;
    std::set<std::string> rewritten;
    std::set<std::string> folders;
    for (FilePlan::Step& w : wanted) {
        Step s;
        s.path = w.path;
        const std::string at = place(origin(w.path));
        if (w.kind == Want::NewFolder) {
            if (there(at) || !other_case(at).empty()) problem(w.path, "already exists"); else folders.insert(w.path);
            continue;
        }
        if (w.kind == Want::Folder) { folders.insert(w.path); if (there(at) && !platform::is_directory(at)) problem(w.path, "is a file"); continue; }
        if (w.kind == Want::Remove) {
            s.kind = Kind::Remove;
            std::string error;
            for (const FilePlan::Step& o : wanted) if (&o != &w && o.kind == Want::Remove && within(w.path, o.path)) problem(w.path, "is removed twice");
            if (!there(place(w.path))) problem(w.path, "does not exist");
            else if (!read_tree(s, error)) problem(w.path, error);
            else if (w.read_as && (s.folder || s.files.size() != 1 || s.files.front().hash != *w.read_as)) problem(w.path, "was edited in the meantime");
            else if (!platform::writable(parent_of(place(w.path)))) problem(w.path, "its folder cannot be changed");
            else removes.push_back(std::move(s));
            continue;
        }
        if (w.kind != Want::Write && w.kind != Want::Copy && w.kind != Want::Change) continue;
        s.kind = Kind::Write;
        s.existed = there(at);
        std::string text;
        // the content of a file that moves here itself is no second step at this place
        const bool moves = std::any_of(steps.begin(), steps.end(), [&](const Step& m) { return m.kind == Kind::Move && m.to == w.path; });
        if (moves ? !rewritten.insert(w.path).second : !target(w.path)) { if (moves) problem(w.path, "two steps end at this place"); continue; }
        for (const FilePlan::Step& o : wanted) if (o.kind == Want::Remove && within(origin(w.path), o.path)) problem(w.path, "is written and removed");
        if (s.existed) {
            if (platform::is_link(at) ? !replaces : !platform::is_regular_file(at)) { problem(w.path, "is no plain file"); continue; }
            if (!replaces && !platform::writable(at)) { problem(w.path, "is read-only"); continue; }
            if (std::string newer; platform::newer_engine_file(at, newer)) { problem(w.path, newer); continue; }
            if (w.kind == Want::Change ? !platform::read_text(at, text) : !seen.hash(at, s.before)) { problem(w.path, "cannot be read"); continue; }
            if (w.kind == Want::Change) s.before = core::content_hash(text);
            s.mode = platform::file_mode(at);
        } else if (const std::string other = w.kind == Want::Change ? std::string() : other_case(at); !other.empty()) {
            problem(w.path, "already exists as " + other);
            continue;
        }
        if (w.kind == Want::Change) {
            std::vector<std::string> left;
            if (!s.existed) { problem(w.path, "does not exist"); continue; }
            if (!apply_values(text, w.values, true, &left)) { problem(w.path, "is no JSON"); continue; }
            if (!left.empty()) { problem(w.path, left.front() + " holds another value than expected"); continue; }
            s.values = std::move(w.values);
            s.bytes = std::move(text);
        } else {
            if (s.existed && !w.read_as) { problem(w.path, "already exists"); continue; }
            if (w.read_as && (!s.existed || *w.read_as != s.before)) { problem(w.path, "was edited in the meantime"); continue; }
            s.bytes = std::move(w.bytes);
            if (w.kind == Want::Copy) s.source = std::move(w.to);
        }
        folder_takes(w.path);
        if (s.source.empty()) s.after = core::content_hash(s.bytes); else if (!seen.hash(s.source, s.after)) { problem(w.path, "its source " + s.source + " cannot be read"); continue; }
        if (!s.existed || s.after != s.before) writes.push_back(std::move(s));
    }
    // the folders the targets need and nobody has yet
    for (const auto* list : {&steps, &writes})
        for (const Step& s : *list) for (std::string up = parent_of(s.kind == Kind::Move ? s.to : s.path); !up.empty(); up = parent_of(up)) folders.insert(up);
    std::vector<Step> all;
    for (const std::string& f : std::set<std::string>(folders)) for (std::string up = f; !up.empty(); up = parent_of(up)) folders.insert(up);
    for (const std::string& f : folders) {
        const std::string at = place(origin(f));
        if (there(at)) continue;
        if (const std::string other = other_case(at); !other.empty()) problem(f, "already exists as " + other);
        Step s;
        s.path = f;
        all.push_back(std::move(s));
    }
    for (auto* list : {&steps, &writes, &removes}) all.insert(all.end(), std::make_move_iterator(list->begin()), std::make_move_iterator(list->end()));
    steps = std::move(all);
    std::uint64_t copies = 0, fresh = 0;
    const std::string root = host.root->resolved() + "/";
    for (const Step& s : steps) {
        if (s.kind == Kind::Write) { fresh += s.bytes.size(); if (!s.source.empty()) (s.source.starts_with(root) ? copies : fresh) += size_of(s.source); if (s.existed) copies += size_of(file_at(s)); }
        for (const Leaf& f : s.files) copies += size_of(place(leaf_path(s, f)));
    }
    bytes = copies;
    room(copies, fresh, problems);
    return problems.empty();
}

// Undo and redo: every file is looked at before the first one changes.
bool FileTransaction::State::turn(platform::FileLock& lock, bool ahead, OnChange on_change, FileResult& r) {
    const auto problem = [&](const std::string& path, std::string reason, bool changed) { r.problems.push_back({path, std::move(reason), changed}); };
    for (const Step& s : steps) {
        for (const std::string* p : {&s.path, &s.to}) {
            if (p == &s.to && s.kind != Kind::Move) continue;
            std::string at, error;
            if (!full(*p, at, error)) { problem(*p, std::move(error), false); return false; }
        }
    }
    if (!lock_project(lock, r.problems) || !settle_open(r.problems)) return false;
    std::uint64_t copies = 0;
    std::vector<std::string> files;
    for (const Step& s : steps) {
        if (s.kind == Kind::Write) { files.push_back(file_at(s)); copies += size_of(files.back()) + (s.kept.empty() ? 0 : size_of(in_entry(s.kept))); files.push_back(in_entry(ahead ? s.stash.empty() ? s.kept : s.stash : s.kept)); }
        if (!ahead) for (const Leaf& f : s.files) { files.push_back(in_entry(f.path.empty() ? s.kept : s.kept + "/" + f.path)); copies += size_of(files.back()); }
    }
    read_ahead(files);
    room(copies, 0, r.problems);
    const std::vector<Step> was = steps;
    const std::uint32_t names_was = names;
    std::set<std::size_t> skip;
    std::vector<Copy> taken;
    const Side start = ahead ? Side::Before : Side::After;
    ListedNames others;
    for (std::size_t i = 0; i < steps.size(); ++i) {
        Step& s = steps[i];
        const Side now = side(s);
        const bool other = now == Side::Other || (s.kind == Kind::Remove && !ahead && now != Side::After);
        // what a turn puts back lands beside no name in other letter case, as in the plan's check
        const auto in_other_case = [&](const std::string& path, const std::string& at, std::string_view except = {}) {
            const std::string name = there(at) ? std::string() : others.other_case(at, except);
            if (!name.empty()) problem(path, "already exists as " + name, false);
            return !name.empty();
        };
        if (s.kind == Kind::Folder) { if (ahead) (void)in_other_case(s.path, place(s.path)); continue; }
        if (s.kind == Kind::Move) {
            const std::string& to = ahead ? s.to : s.path, & from = ahead ? s.path : s.to;
            if (other) problem(to, there(place(to)) ? "something else is at this place now" : "the moved file is gone", false);
            else if (!case_only(s)) (void)in_other_case(to, place(to), parent_of(from) == parent_of(to) ? name_of(from) : std::string());
            continue;
        }
        if (s.kind == Kind::Remove && !ahead) {
            if (other) problem(s.path, "something new is at this place", false);
            else if (in_other_case(s.path, place(s.path))) continue;
            for (const Leaf& f : s.files) if (!there(in_entry(f.path.empty() ? s.kept : s.kept + "/" + f.path))) { problem(leaf_path(s, f), "its kept copy is gone", false); break; }
            continue;
        }
        const std::string at = s.kind == Kind::Write ? file_at(s) : place(s.path);
        const bool merges = s.kind == Kind::Write && other && !s.values.empty() && there(at);
        if (s.kind == Kind::Write && (ahead || s.existed) && in_other_case(s.path, at)) continue;
        if (there(at) && !platform::writable(at)) { problem(s.path, "is read-only", false); continue; }
        if (merges) continue;
        if (other) {
            if (on_change == OnChange::Refuse) { problem(s.path, there(at) ? "was edited since" : "was removed since", true); continue; }
            if (on_change == OnChange::Leave) { skip.insert(i); r.left.push_back(s.path); continue; }
            // what stands there takes the place of the side it had, so the other direction brings it back
            std::string error;
            if (s.kind == Kind::Remove) { if (!read_tree(s, error) || !keep(s, error)) problem(s.path, error, false); continue; }
            s.values.clear();
            ContentHash h;
            if (there(at) && !seen.hash(at, h)) { problem(s.path, "cannot be read", false); continue; }
            if (!ahead) { if (there(at)) s.after = h; }
            else { s.existed = there(at); if (s.existed) { s.before = h; s.mode = platform::file_mode(at); if (!keep(s, error)) { problem(s.path, error, false); continue; } } }
        }
        if (s.kind == Kind::Remove) continue;
        if (ahead) { if (now != Side::After && s.values.empty() && (s.stash.empty() || !there(in_entry(s.stash)))) problem(s.path, "its new content is not kept any more", false); continue; }
        if (s.existed && !there(in_entry(s.kept))) problem(s.path, "its kept copy is gone", false);
        // the content this undo takes away, for the redo
        if (now != start && !other) continue;
        if (ContentHash h; there(at) && (s.stash.empty() || !seen.hash(in_entry(s.stash), h) || h != s.after)) { s.stash = new_name("after", s.path); taken.push_back({at, in_entry(s.stash), s.after, &s.path}); bytes += size_of(at); }
    }
    if (std::string path, error; r.problems.empty() && !make(taken, path, error)) problem(path, error, false);
    if (r.problems.empty() && run_files(ahead, skip, r)) return true;
    const bool stuck = std::any_of(r.problems.begin(), r.problems.end(), [](const FileProblem& x) { return x.reason.starts_with("could not be put back"); });
    steps = was;
    names = std::max(names, names_was);
    r.left.clear();
    if (!dead && !stuck) close_journal(applied ? "done" : "undone");  // as the steps are again
    return false;
}

bool FileTransaction::State::start(platform::FileLock& lock, FilePlan& plan, FileResult& result) {
    if (!lock_project(lock, result.problems) || !settle_open(result.problems)) return false;
    if (!build(plan, result.problems)) return false;
    plan = FilePlan({});  // the contents are in the steps now
    std::string error, path;
    if (!store.make("files", what, id, error)) { result.problems.push_back({what, error, false}); return false; }
    store.hold(id);
    std::vector<Copy> copies;
    for (Step& s : steps) {
        if (const FileFault f = fault("keep " + s.path); f != FileFault::None) { result.problems.push_back({s.path, "a test stopped it", false}); if (f == FileFault::Fail) drop_entry(); return false; }
        name_kept(s);
        list_kept(s, copies);
    }
    if (!make(copies, path, error)) { result.problems.push_back({path, error, false}); drop_entry(); return false; }
    return run_files(true, {}, result);
}

FileTransaction::FileTransaction(std::unique_ptr<State> state) : state_(std::move(state)) {}
FileTransaction::~FileTransaction() { if (!state_->id.empty()) state_->store.release(state_->id); }
bool FileTransaction::applied() const noexcept { return state_->applied; }
const std::string& FileTransaction::kept_id() const noexcept { return state_->id; }
bool FileTransaction::absorb(const FileTransaction& newer) {
    using Step = State::Step;
    State& own = *state_;
    const State& next = *newer.state_;
    const auto stands = [](const State& s) { return s.applied && !s.passing && !s.trash && !s.dead && !s.id.empty() && s.did.empty() && s.host.root != nullptr; };
    const auto follows = [](const std::shared_ptr<FileParticipant>& x) { return x->follows_files(); };
    if (&own == &next || !stands(own) || !stands(next) || next.steps.empty() || own.host.kept != next.host.kept || own.host.root->resolved() != next.host.root->resolved()) return false;
    if (!std::ranges::all_of(own.participants, follows) || !std::ranges::all_of(next.participants, follows)) return false;
    const auto sets = [](const Step& s) {
        return s.kind == State::Kind::Write && s.existed && !s.values.empty() && s.source.empty() && s.beside.empty() &&
               std::ranges::all_of(s.values, [](const ValueChange& v) { return v.before.has_value() && v.after.has_value(); });
    };
    // looked at whole before the first value changes
    std::vector<std::pair<Step*, std::vector<ValueChange>>> joined;
    for (const Step& later : next.steps) {
        const auto first = std::ranges::find_if(own.steps, [&](const Step& s) { return s.kind == State::Kind::Write && s.path == later.path; });
        if (!sets(later) || first == own.steps.end() || !sets(*first) || first->after != later.before) return false;
        std::vector<ValueChange> values = first->values;
        for (const ValueChange& v : later.values) {
            const auto same_place = std::ranges::find_if(values, [&](const ValueChange& x) { return x.pointer == v.pointer; });
            if (same_place == values.end()) { values.push_back(v); continue; }
            if (!same(*same_place->after, *v.before)) return false;
            same_place->after = v.after;
        }
        joined.emplace_back(&*first, std::move(values));
    }
    for (std::size_t i = 0; i < joined.size(); ++i) {
        Step& s = *joined[i].first;
        s.values = std::move(joined[i].second);
        s.after = next.steps[i].after;
        s.stash.clear();  // of a state in between: the next undo keeps the last one
    }
    return true;
}
bool FileTransaction::has_write(std::string_view path) const noexcept {
    if (!state_->applied || state_->passing || state_->id.empty() || !state_->participants.empty()) return false;
    return std::any_of(state_->steps.begin(), state_->steps.end(), [&](const State::Step& s) { return s.kind == State::Kind::Write && s.path == path; });
}
FileResult FileTransaction::update_writes(std::vector<WriteUpdate> writes) {
    FileResult r;
    State& st = *state_;
    const auto problem = [&](const std::string& path, std::string reason, bool changed) { r.problems.push_back({path, std::move(reason), changed}); };
    if (!st.applied || st.passing || st.id.empty() || !st.participants.empty()) {
        problem(st.what, "step cannot be updated in place", false);
        return r;
    }
    st.ask(true, OnChange::Refuse, r.problems);
    if (!r.problems.empty()) return r;
    platform::FileLock lock;
    if (!st.lock_project(lock, r.problems) || !st.settle_open(r.problems)) return r;

    struct Target { std::size_t index = 0; std::string bytes; ContentHash after; };
    std::vector<Target> targets;
    targets.reserve(writes.size());
    std::uint64_t fresh = 0;
    for (WriteUpdate& w : writes) {
        const auto it = std::find_if(st.steps.begin(), st.steps.end(), [&](const State::Step& s) { return s.kind == State::Kind::Write && s.path == w.path; });
        if (it == st.steps.end()) { problem(w.path, "is not part of this step", false); continue; }
        std::string resolved_at, resolve_err;
        if (!st.full(w.path, resolved_at, resolve_err)) { problem(w.path, std::move(resolve_err), false); continue; }
        const std::string at = st.file_at(*it);
        if (!there(at)) { problem(w.path, "was removed since", true); continue; }
        if (platform::is_link(at) ? !st.replaces : !platform::is_regular_file(at)) { problem(w.path, "is no plain file", false); continue; }
        if (!st.replaces && !platform::writable(at)) { problem(w.path, "is read-only", false); continue; }
        ContentHash now;
        if (!st.seen.hash(at, now)) { problem(w.path, "cannot be read", false); continue; }
        if (now != it->after || (w.read_as && *w.read_as != now)) { problem(w.path, "was edited in the meantime", true); continue; }
        const ContentHash next = core::content_hash(w.bytes);
        if (next == it->after) continue;
        fresh += w.bytes.size();
        targets.push_back({static_cast<std::size_t>(it - st.steps.begin()), std::move(w.bytes), next});
    }
    if (!r.problems.empty()) return r;
    if (targets.empty()) { r.ok = true; return r; }
    st.room(0, fresh, r.problems);
    if (!r.problems.empty()) return r;

    const std::vector<State::Step> prev_steps = st.steps;
    std::vector<std::string> old_stashes;
    for (Target& t : targets) {
        State::Step& step = st.steps[t.index];
        const FileFault cf = fault("content " + step.path);
        if (cf == FileFault::Crash) {
            st.die();
            st.drop_beside();
            st.steps = prev_steps;
            problem(step.path, "the process ended here", false);
            return r;
        }
        const std::string to = st.beside_of(step);
        if (cf == FileFault::Fail || !platform::write_text(to, t.bytes)) {
            st.drop_beside();
            st.steps = prev_steps;
            problem(step.path, "cannot be written", false);
            return r;
        }
        if (step.existed && step.mode != 0) (void)platform::set_file_mode(to, step.mode);
        step.beside = to;
        step.prev_after = prev_steps[t.index].after;
        step.has_prev_after = true;
        step.after = t.after;
        if (!step.stash.empty()) { old_stashes.push_back(step.stash); step.stash.clear(); }
        step.values.clear();
    }
    if (!st.store.mark(st.id, KeptStore::Mark::Open) || !st.write_journal("applying")) {
        if (st.dead) { problem(st.what, "the process ended here", false); return r; }
        st.drop_beside();
        st.steps = prev_steps;
        st.close_journal("done");
        problem(st.what, "the journal cannot be written in " + st.store.path(st.id), false);
        return r;
    }
    st.did.clear();
    bool ok = true;
    Patience patience;
    for (const Target& t : targets) {
        State::Step& step = st.steps[t.index];
        const std::string at = st.file_at(step);
        const std::string from = step.beside;
        st.touched.insert(parent_of(at));
        std::string err;
        bool crashed = false;
        const bool moved = patience(step.path, [&] {
            err.clear();
            const FileFault wf = fault("write " + step.path);
            if (wf == FileFault::Crash) { st.die(); crashed = true; err = "the process ended here"; return false; }
            if (wf == FileFault::Fail) { err = "a test stopped it"; return false; }
#if defined(_WIN32)
            if (platform::replace_flushed_file(from, at)) return true;
            err = "cannot be replaced: another program may have it open";
            return false;
#else
            return platform::rename(from, at, &err);
#endif
        }, [&] { return crashed || st.newer(step); });
        if (crashed) { problem(step.path, err, false); return r; }
        if (moved) {
            step.beside.clear();
            st.seen.moved(from, at, step.after);
            st.did.push_back(t.index);
        } else {
            ok = false;
            problem(step.path, err.empty() ? "cannot be written" : err, false);
            break;
        }
    }
    if (ok && !st.sync_touched()) { ok = false; problem(st.what, "its folders cannot be flushed to the disk", false); }
    if (!ok) {
        if (st.did.empty()) {
            st.drop_beside();
            st.steps = prev_steps;
            st.close_journal("done");
        } else {
            st.take_back(true, r);
            st.applied = false;
        }
        return r;
    }
    for (const Target& t : targets) {
        st.steps[t.index].has_prev_after = false;
        st.steps[t.index].prev_after = {};
    }
    if (!st.write_journal("done")) {
        if (st.dead) { problem(st.what, "the process ended here", false); return r; }
        st.take_back(true, r);
        st.applied = false;
        problem(st.what, "the journal cannot be written", false);
        return r;
    }
    st.store.unmark(st.id);
    st.store.describe(st.id, st.what, st.bytes);
    for (const std::string& stash : old_stashes) (void)platform::remove_file(st.in_entry(stash));
    r.ok = true;
    return r;
}
FileResult FileTransaction::undo(OnChange on_change) { return turn(false, on_change); }
FileResult FileTransaction::redo(OnChange on_change) { return turn(true, on_change); }
FileResult FileTransaction::turn(bool forward, OnChange on_change) {
    FileResult r;
    const std::unique_ptr<FileRun> run = FileRun::begin(std::shared_ptr<FileTransaction>(std::shared_ptr<FileTransaction>(), this), forward, on_change, r);
    if (run == nullptr) return r;
    run->files();
    (void)run->end(r);
    return r;
}

// ---- a run in its three parts ----
FileRun::FileRun(std::shared_ptr<FileTransaction> files, FilePlan plan, bool first, bool forward, OnChange on_change) : files_(std::move(files)), plan_(std::move(plan)), first_(first), forward_(forward), on_change_(on_change) {}
FileRun::~FileRun() = default;
std::unique_ptr<FileRun> FileRun::begin(const FileTransactionHost& host, FilePlan plan, FileResult& result) {
    result = {};
    auto state = std::make_unique<FileTransaction::State>(host);
    state->what = plan.what;
    state->participants = plan.participants_;
    state->ask(true, OnChange::Refuse, result.problems);
    if (!result.problems.empty()) return nullptr;
    return std::unique_ptr<FileRun>(new FileRun(std::shared_ptr<FileTransaction>(new FileTransaction(std::move(state))), std::move(plan), true, true, OnChange::Refuse));
}
std::unique_ptr<FileRun> FileRun::begin(std::shared_ptr<FileTransaction> files, bool forward, OnChange on_change, FileResult& result) {
    result = {};
    FileTransaction::State& s = *files->state_;
    if (s.applied == forward) { result.problems.push_back({s.what, forward ? "is applied already" : "is undone already", false}); return nullptr; }
    s.ask(forward, on_change, result.problems);
    if (!result.problems.empty()) { for (FileProblem& p : result.problems) p.whole = p.path == s.what; return nullptr; }
    return std::unique_ptr<FileRun>(new FileRun(std::move(files), FilePlan({}), false, forward, on_change));
}
namespace { void name_whole(FileResult& r, const std::string& what) { for (FileProblem& p : r.problems) p.whole = p.path == what; } }
void FileRun::watch(std::function<void(std::string_view, std::size_t, std::size_t)> progress, std::function<bool()> cancelled) {
    files_->state_->host.progress = std::move(progress);
    files_->state_->host.cancelled = std::move(cancelled);
}
void FileRun::files() {
    FileTransaction::State& s = *files_->state_;
    ran_ = (first_ ? s.start(lock_, plan_, result_) : s.turn(lock_, forward_, on_change_, result_)) && s.run_beside(forward_, result_);
}
void FileRun::turn_states() { if (!std::exchange(turning_, true)) turned_ = ran_ && files_->state_->turn_states(forward_, on_change_, result_); }
void FileRun::write_end() { if (!std::exchange(writing_, true)) written_ = turned_ && files_->state_->write_end(forward_, result_); }
std::shared_ptr<FileTransaction> FileRun::end(FileResult& result) {
    FileTransaction::State& s = *files_->state_;
    turn_states();
    write_end();
    result_.ok = ran_ && s.end_states(forward_, on_change_, written_, result_);
    lock_.release();
    watch({}, {});
    result = std::move(result_);
    name_whole(result, s.what);
    if (!result.ok) return nullptr;
    for (FileTransaction::State::Step& step : s.steps) { std::string().swap(step.bytes); step.source.clear(); }
    return files_;
}
std::size_t FilePlan::weight() const { return steps_.size(); }
std::vector<std::string> FilePlan::touched(std::string_view folder) const {
    std::set<std::string> paths;
    const auto add = [&](const std::string& p) { if (p.size() > folder.size() && p.starts_with(folder)) paths.insert(p.substr(folder.size())); };
    for (const Step& step : steps_) { add(step.path); if (step.kind == Step::Kind::Move) add(step.to); }
    return {paths.begin(), paths.end()};
}

std::vector<FileProblem> FileTransaction::check(const FileTransactionHost& host, const FilePlan& plan) {
    State s(host);
    std::vector<FileProblem> problems;
    s.what = plan.what;
    s.participants = plan.participants_;
    s.ask(true, OnChange::Refuse, problems);
    if (!problems.empty()) return problems;
    (void)s.build(plan, problems);
    return problems;
}

std::shared_ptr<FileTransaction> FileTransaction::apply(const FileTransactionHost& host, FilePlan plan, FileResult& result) {
    const std::unique_ptr<FileRun> run = FileRun::begin(host, std::move(plan), result);
    if (run == nullptr) return nullptr;
    run->files();
    return run->end(result);
}

std::shared_ptr<FileTransaction> FileTransaction::open(const FileTransactionHost& host, std::string_view id, FileResult& result) {
    result = {};
    auto state = std::make_unique<State>(host);
    State& s = *state;
    const std::string name(id);
    const std::vector<KeptEntry> entries = s.store.list();
    const auto entry = std::find_if(entries.begin(), entries.end(), [&](const KeptEntry& e) { return e.id == name; });
    if (entry == entries.end()) { result.problems.push_back({name, "is no kept entry", false}); return nullptr; }
    s.id = name;
    s.what = entry->what;
    s.bytes = entry->bytes;
    std::string stands;
    if (!there(s.in_entry("journal.json")) || !s.read_journal(stands)) { result.problems.push_back({entry->what, "has no journal of files", false}); return nullptr; }
    if (stands != "done" && stands != "undone") { result.problems.push_back({entry->what, "was not finished (" + stands + ")", false}); return nullptr; }
    s.applied = stands == "done";
    s.store.hold(s.id);
    result.ok = true;
    return std::shared_ptr<FileTransaction>(new FileTransaction(std::move(state)));
}

std::vector<FileTransaction::Recovered> FileTransaction::recover(const FileTransactionHost& host) { return locked(host, false); }
std::vector<FileTransaction::Recovered> FileTransaction::settle(const FileTransactionHost& host) { return locked(host, true); }
bool FileTransaction::left_open(const FileTransactionHost& host) { return KeptStore(host.kept).left_open(); }
std::vector<FileTransaction::Recovered> FileTransaction::locked(const FileTransactionHost& host, bool all) {
    const KeptStore store(host.kept);
    const bool open = store.left_open();
    bool whole = true;
    if (!open && store.marked(KeptStore::Mark::Stuck, &whole).empty() && whole) return {};
    State guard(host);
    guard.what = "File steps";
    platform::FileLock lock;
    if (std::vector<FileProblem> busy; !guard.lock_project(lock, busy)) {
        std::vector<Recovered> out;
        if (open) { out.push_back({{}, "A file step", {}, 0, {}, {}, {}}); out.back().result.problems = std::move(busy); }
        return out;
    }
    return State::take_back_open(guard, all);
}

std::string FileTransaction::text(const Recovered& r) {
    if (r.id.empty()) return "An open file step was not looked at: " + r.result.text();
    std::string out = "\"" + r.what + "\" was not finished when its editor ended. ";
    out += r.restored == 0 && r.result.ok ? "Nothing had to be taken back." : r.result.ok ? (r.restored == 1 ? std::string("1 file or folder is") : std::to_string(r.restored) + " files and folders are") + " back as before it." : (r.open ? "It could not be taken back yet, and the next look tries again:\n" : "Not everything could be taken back, and it is not tried again:\n") + r.result.text();
    if (!r.result.left.empty()) {
        out += "\nLeft as they are, since they were written later:";
        for (std::size_t i = 0; i < r.result.left.size() && i < 10; ++i) out += "\n" + r.result.left[i];
        if (r.result.left.size() > 10) out += "\nand " + std::to_string(r.result.left.size() - 10) + " more";
    }
    return out + " (entry " + r.id + " in cache/recovery/kept)";
}

FileTransaction::GivenUp FileTransaction::give_up(const FileTransactionHost& host, std::string_view id) {
    GivenUp out;
    out.id = id;
    State s(host);
    s.what = "Give up a file step";
    platform::FileLock lock;
    if (std::vector<FileProblem> busy; !s.lock_project(lock, busy)) { out.error = busy.empty() ? "the project's files are in use" : busy.front().reason; return out; }
    const auto open = [&](bool& whole) { const std::vector<std::string> all = s.store.marked(KeptStore::Mark::Open, &whole); return std::find(all.begin(), all.end(), out.id) != all.end(); };
    bool whole = true;
    if (!open(whole)) { out.error = whole ? out.id + " is no file step that was cut short" : s.store.folder() + " cannot be read to its end: look at the disk, then try again"; return out; }
    s.id = out.id;
    std::string state, unread;
    bool foreign = false;
    const bool read = s.read_journal(state, &foreign, &unread);
    const auto unseen = [&](const State::Step& step) { bool now = false; std::string path, why; return s.bad(step, path, why, now) && now; };
    if (unread.empty() && (!read || platform::confined() || std::ranges::none_of(s.steps, unseen))) { out.error = "the journal of " + out.id + " can be read and its files can be reached, so the step is not given up: the next save or opening of the project settles it"; return out; }
    out.what = "A file step";
    for (const KeptEntry& e : s.store.list()) if (e.id == out.id) out.what = e.what;
    std::set<std::string> named;
    const std::function<void(const std::string&, const std::string&)> walk = [&](const std::string& folder, const std::string& relative) {
        std::vector<platform::FileInfo> all;
        (void)platform::list_if_there(folder, all);
        for (const platform::FileInfo& f : all) {
            const std::string at = relative.empty() ? f.name : relative + "/" + f.name;
            if (f.directory) walk(platform::join(folder, f.name), at);
            else if (at.find('/') == std::string::npos && digits(at) == at.size()) ++out.unnamed;  // new_name's of a passing step
            else named.insert(at);
        }
    };
    for (const State::Step& step : s.steps) for (const std::string* path : {&step.path, &step.to}) if (!path->empty()) named.insert(*path);
    out.journal = !s.steps.empty();
    if (!out.journal) for (const char* kept : {"files", "after"}) walk(s.in_entry(kept), {});
    out.files.assign(named.begin(), named.end());
    s.set_aside(out.journal ? "journal.given-up.json" : "journal.unreadable.json");
    out.ok = !open(whole) && whole;
    if (!out.ok) out.error = "the step stays open: see that " + s.store.folder() + " can be written, then try again";
    return out;
}

std::string FileTransaction::text(const GivenUp& g) {
    if (!g.ok) return g.error;
    std::string out = "\"" + g.what + "\" was given up and is not taken back any more. Its files stay as they are.";
    if (!g.files.empty()) out += " These may be half changed:";
    for (std::size_t i = 0; i < g.files.size() && i < 10; ++i) out += "\n" + g.files[i];
    if (g.files.size() > 10) out += "\nand " + std::to_string(g.files.size() - 10) + " more";
    if (g.unnamed != 0) out += "\n" + std::to_string(g.unnamed) + " more kept copies belong to files that the journal alone names.";
    return out + (g.journal ? " (entry " : "\nFiles it had made or moved are not in this list. (entry ") + g.id + " in cache/recovery/kept)";
}

// The caller holds the project's lock. `all` sets aside a journal of another version too.
std::vector<FileTransaction::Recovered> FileTransaction::State::take_back_open(State& guard, bool all) {
    std::vector<Recovered> out;
    const FileTransactionHost& host = guard.host;
    const KeptStore& store = guard.store;
    bool opens = true, stucks = true, whole = true;
    const std::vector<std::string> open = store.marked(KeptStore::Mark::Open, &opens), stuck = store.marked(KeptStore::Mark::Stuck, &stucks);
    const auto in = [](const std::vector<std::string>& ids, const std::string& id) { return std::find(ids.begin(), ids.end(), id) != ids.end(); };
    std::vector<KeptEntry> entries = store.list(&whole);
    if (!opens || !stucks || !whole) {  // a later step nobody saw would lose what it wrote
        Recovered r{{}, "A file step", {}, 0, {}, {}, {}};
        r.result.problems.push_back({"A file step", store.folder() + " cannot be read to its end, so nothing was taken back: look at the disk, then try again", false});
        out.push_back(std::move(r));
        return out;
    }
    for (const std::string& id : open) {
        if (std::any_of(entries.begin(), entries.end(), [&](const KeptEntry& e) { return e.id == id; })) continue;
        if (missing(store.path(id))) { store.unmark(id); continue; }
        // its description cannot be read, its journal may be: the id begins with its time
        const std::int64_t made = static_cast<std::int64_t>(std::strtoll(id.c_str(), nullptr, 10)) * 1'000'000;
        entries.insert(std::find_if(entries.begin(), entries.end(), [&](const KeptEntry& e) { return e.kept_wall_ns < made; }), KeptEntry{id, "files", "A file step", made, 0});
    }
    // from the newest on: what a finished step wrote after a broken one is never taken back with it
    std::set<std::string> later;
    const auto written_later = [&](const std::string& path) { return !path.empty() && std::any_of(later.begin(), later.end(), [&](const std::string& l) { return within(path, l) || within(l, path); }); };
    std::size_t left = open.size() + stuck.size();
    for (const KeptEntry& e : entries) {
        if (left == 0) break;
        const bool was_stuck = in(stuck, e.id), marked = was_stuck || in(open, e.id);
        if (marked) --left;
        State s(host);
        s.id = e.id;
        s.what = e.what;
        std::string state, unread;
        bool foreign = false;
        const bool has = !missing(s.in_entry("journal.json")), read = has && s.read_journal(state, &foreign, &unread);
        if (was_stuck) { if (has) s.set_aside("journal.stuck.json"); continue; }  // an older engine left it to be tried again
        if (!marked || (read && (state == "done" || state == "undone"))) {
            if (marked) store.unmark(e.id);
            if (read && state == "done") for (const State::Step& step : s.steps) for (const std::string* p : {&step.path, &step.to}) if (!p->empty()) later.insert(*p);
            continue;
        }
        if (!has) { store.unmark(e.id); continue; }  // it had changed nothing yet
        Recovered r{e.id, e.what, {}, 0, {}, {}, {}};
        if (!unread.empty()) {
            r.open = r.unread = true;
            r.result.problems.push_back({e.what, "its journal " + s.in_entry("journal.json") + " cannot be read now (" + unread + "). Its files stay as they are and may be half changed, their kept copies are in " + store.path(e.id) + ", and nothing is saved until the step is back. See that the journal can be read and try again; when it never reads again, project.recover give_up=" + e.id + " gives the step up and saves go on", false});
            out.push_back(std::move(r));
            continue;
        }
        if (!read) {
            r.open = foreign && !all;
            r.result.problems.push_back({e.what, foreign && !all ? "its journal is from another version of the engine: open the project with that one first" : std::string("its journal ") + (foreign ? "is from another version of the engine" : "cannot be read") + ", so its files stay as they are; their kept copies are in " + store.path(e.id), false});
            if (!foreign || all) s.set_aside(foreign ? "journal.other-version.json" : "journal.unreadable.json");
            out.push_back(std::move(r));
            continue;
        }
        r.note = s.note;
        bool unseen = false;
        if (platform::confined()) {
            std::string bad_path, bad_why;
            for (const State::Step& step : s.steps) if (s.bad(step, bad_path, bad_why, unseen)) break;
            if (!bad_path.empty()) {
                r.open = true;
                r.result.problems.push_back({bad_path, bad_why + "; left open to try again", false});
                out.push_back(std::move(r));
                continue;
            }
        }
        // a path that cannot be looked at now may be fine at the next look: then the whole step waits, with what is back already
        const auto waits = [&](const std::string& path, const std::string& why) {
            s.sync_touched();
            r.moves.clear();
            r.made.clear();
            r.open = r.unread = true;
            r.result.problems.push_back({path, "cannot be looked at now (" + why + "). The files of the step may be half changed, their kept copies are in " + store.path(e.id) + ", and nothing is saved until the step is back. See that the path can be reached and try again; when it never can, project.recover give_up=" + e.id + " gives the step up: its way back is thrown away, the files stay as they are now, the kept copies stay in that folder, and saves go on", false});
            out.push_back(std::move(r));
        };
        const auto never = [] { return false; };
        Patience patience;
        std::map<std::string, std::set<std::string>> written;  // by folder
        std::string lost_at;
        if (!patience(e.what, [&] {
                written.clear();
                s.lost = false;
                for (const State::Step& step : s.steps) {
                    if (step.kind != State::Kind::Write) continue;
                    if (const std::string at = s.file_at(step); !at.empty()) written[parent_of(at)].insert(name_of(at));
                    if (s.lost) { lost_at = step.path; return false; }
                }
                return true;
            }, never)) { waits(lost_at, "a folder on the way does not answer"); continue; }
        // contents that never took their place, some of them half written: first, or a new folder is not empty
        for (const auto& [folder, places] : written) {
            std::vector<platform::FileInfo> all_there;
            (void)platform::list_directory(folder, all_there);
            for (const platform::FileInfo& f : all_there) {
                const std::size_t end = f.name.rfind(kOnTheWay);
                const std::uint32_t process = end == std::string::npos ? 0 : made_by(std::string_view(f.name).substr(end + kOnTheWay.size()));  // an old content on its way back
                const bool ended = process != 0 && places.contains(f.name.substr(0, end)) && !platform::process_alive(process);
                if (!f.directory && (ended || f.name.find(std::string(kOnTheWay) + e.id) != std::string::npos)) (void)platform::remove_file(platform::join(folder, f.name));
            }
        }
        const auto kept_note = [&](const State::Step& step) {
            return !step.kept.empty() ? "; its kept copy is in " + store.path(e.id) : std::string();
        };
        bool stopped = false;
        for (std::size_t i = s.steps.size(); i-- > 0;) {
            State::Step& step = s.steps[i];
            if (step.kind == State::Kind::Move) r.moves.emplace_back(step.path, step.to);
            if (step.kind == State::Kind::Write && !step.existed) r.made.push_back(step.path);
            std::string bad_path, bad_why;
            State::Side now = State::Side::Other;
            const auto look = [&] {
                bad_path.clear();
                if (s.bad(step, bad_path, bad_why, unseen)) return !unseen;
                s.lost = false;
                now = s.side(step);
                if (s.lost) { bad_path = step.path; bad_why = "a folder on the way does not answer"; }
                return !s.lost;
            };
            if (!patience(step.path, look, never)) { waits(bad_path, bad_why); stopped = true; break; }
            if (!bad_path.empty()) {
                if (written_later(step.path) || written_later(step.to)) r.result.left.push_back(step.path);
                else r.result.problems.push_back({bad_path, bad_why + kept_note(step), false});
                continue;
            }
            if (now == State::Side::Before) continue;
            if (written_later(step.path) || written_later(step.to)) { r.result.left.push_back(step.path); continue; }
            std::string error = "was removed in the meantime";
            const bool gone = step.kind == State::Kind::Write && step.existed && !there(s.file_at(step));
            const std::size_t left_before = r.result.left.size();
            const auto turn_back = [&] {
                error.clear();
                r.result.left.resize(left_before);
                s.lost = false;
                return s.back(step, r.result.left, error) && !s.lost;
            };
            if (!gone && patience(step.path, turn_back, [&] { return !s.lost && s.newer(step); })) { ++r.restored; for (const std::string* t : {&step.path, &step.to}) if (!t->empty()) s.touched.insert(parent_of(s.place(*t))); }
            else if (s.lost) { r.result.left.resize(left_before); waits(step.path, "a folder on the way does not answer"); stopped = true; break; }
            else r.result.problems.push_back({step.path, error + kept_note(step), false});
        }
        if (stopped) continue;
        if (!s.sync_touched()) {  // not safely back yet: it stays open and is done again
            r.open = true;
            r.result.problems.push_back({e.what, "its folders cannot be flushed to the disk; this is tried again", false});
            out.push_back(std::move(r));
            continue;
        }
        r.result.ok = r.result.problems.empty();
        s.close_journal(r.result.ok ? "rolled back" : "stuck");
        if (!r.result.ok) store.describe(e.id, e.what + " (not restored whole)", e.bytes);
        out.push_back(std::move(r));
    }
    return out;
}

std::vector<std::string> FileTransaction::leftovers(const FileTransactionHost& host, const std::function<bool()>& stopped) {
    std::vector<std::string> out, folders;
    const std::string root = host.root != nullptr ? host.root->resolved() : std::string();
    if (!root.empty()) folders.push_back(root);
    while (!folders.empty() && !stopped()) {
        const std::string folder = std::move(folders.back());
        folders.pop_back();
        std::vector<platform::FileInfo> all;
        (void)platform::list_directory(folder, all);
        for (const platform::FileInfo& f : all) {
            if (f.link) continue;
            if (!f.directory) { if (!entry_of(f.name).empty()) out.push_back(platform::join(folder, f.name)); }
            else if (!f.name.starts_with('.') && (folder != root || (f.name != "cache" && f.name != "builds"))) folders.push_back(platform::join(folder, f.name));
        }
    }
    return out;
}

FileTransaction::Cleared FileTransaction::clear_leftovers(const FileTransactionHost& host, const std::vector<std::string>& files, const std::function<bool()>& stopped) {
    constexpr std::size_t kAtOnce = 64;             // a step that waits for the lock gets it after these
    constexpr std::int64_t kBetween = 30'000'000;  // longer than such a step waits before it asks again
    Cleared out;
    State guard(host);
    guard.what = "File steps";
    for (std::size_t first = 0; first < files.size() && !stopped(); first += kAtOnce) {
        if (first != 0) platform::sleep_ns(kBetween);
        platform::FileLock lock;
        if (std::vector<FileProblem> busy; !guard.lock_project(lock, busy)) break;  // the next opening looks again
        std::set<std::string, std::less<>> open;
        bool whole = true, marks = true;
        for (const KeptStore::Mark m : {KeptStore::Mark::Open, KeptStore::Mark::Stuck}) {
            for (std::string& id : guard.store.marked(m, &marks)) open.insert(std::move(id));
            whole = whole && marks;
        }
        if (!whole) break;  // a step whose mark nobody saw may need them
        for (std::size_t i = first; i < std::min(files.size(), first + kAtOnce); ++i) {
            const std::string name = name_of(files[i]);
            const std::string_view id = entry_of(name);
            if (id.empty() || open.contains(id) || platform::process_alive(maker_of(id)) || !there(files[i])) continue;
            ++(platform::remove_file(files[i]) ? out.removed : out.refused);
        }
    }
    return out;
}

bool resolve_project_file(const platform::ResolvedRoot& root, std::string_view relative, std::string& out, std::string& error, bool for_write, platform::PathRefusal* refusal) {
    out.clear();
    platform::PathRefusal own = platform::PathRefusal::None, &why = refusal != nullptr ? *refusal : own;
    if (root.inside(relative, out, error, platform::FolderItself::Refused, &why)) return true;
    if (why != platform::PathRefusal::Leaves) return false;
    std::string folded, fold_err;
    if (!platform::fold_relative(relative, folded, fold_err)) return false;
    const std::string root_dir = root.resolved();
    if (root_dir.empty()) return false;
    const std::string via_root = platform::join(root_dir, folded);
    std::string confine_err;
    const bool root_admitted = for_write ? platform::confinement_admits_write(via_root, confine_err) : platform::confinement_admits_read(via_root, confine_err);
    if (!root_admitted) {
        if (!confine_err.empty()) error = std::move(confine_err);
        return false;
    }
    // Resolve existing linked folders on the way, leaving the final leaf untouched so leaf links stay refused.
    std::string cur = root_dir;
    std::size_t pos = 0;
    while (pos < folded.size()) {
        const std::size_t slash = folded.find('/', pos);
        if (slash == std::string::npos) { cur = platform::join(cur, std::string_view(folded).substr(pos)); break; }
        const std::string next = platform::join(cur, std::string_view(folded).substr(pos, slash - pos));
        const platform::detail::EntryKind kind = platform::detail::entry_kind(next);
        if (kind == platform::detail::EntryKind::Missing) { cur = platform::join(cur, std::string_view(folded).substr(pos)); break; }
        if (kind == platform::detail::EntryKind::Invalid) return false;
        if (kind == platform::detail::EntryKind::Unknown) { why = platform::PathRefusal::Unexaminable; return false; }
        if (kind == platform::detail::EntryKind::Link) {
            const std::string target = platform::resolved_path(next);
            if (target.empty()) return false;
            cur = target;
        } else {
            cur = next;
        }
        pos = slash + 1;
    }
    const bool target_admitted = for_write ? platform::confinement_admits_write(cur, confine_err) : platform::confinement_admits_read(cur, confine_err);
    if (!target_admitted) {
        if (!confine_err.empty()) error = std::move(confine_err);
        return false;
    }
    out = std::move(cur);
    error.clear();
    return true;
}

}  // namespace jage::editor
