// System integration (manual 04, "System integration"): the record and its checks, the freedesktop entry, the PATH entry, each system's entries inside a temporary home.
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/integration.hpp"
#include "jage/platform/process.hpp"
#include "jage/test/test.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace {

namespace p = jage::platform;

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

p::IntegrationEntry entry(p::IntegrationGroup group, p::IntegrationChange change, std::string path) {
    p::IntegrationEntry e;
    e.group = group;
    e.change = change;
    e.path = std::move(path);
    return e;
}

void walk(const std::string& root, const std::string& dir, std::vector<std::string>& out) {
    std::vector<p::FileInfo> items;
    if (!p::list_directory(dir, items)) return;
    for (const p::FileInfo& i : items) {
        const std::string full = p::join(dir, i.name), rel = full.substr(root.size());
        if (i.name == "mimeinfo.cache") continue;
        if (i.link) {
            out.push_back(rel + " -> " + p::resolved_path(full));
        } else if (i.directory) {
            out.push_back(rel + "/");
            walk(root, full, out);
        } else {
            std::string text;
            out.push_back(rel + " = " + (p::read_text(full, text) ? text : std::string("?")));
        }
    }
}

// Every folder, file with its bytes and link with its target below `root`; a folder's mimeinfo.cache belongs to no record and is left out.
std::vector<std::string> tree(const std::string& root) {
    std::vector<std::string> out;
    walk(root, root, out);
    return out;
}

std::string png(std::uint32_t w, std::uint32_t h) {
    std::string b = "\x89PNG\r\n\x1a\n";
    b += std::string("\0\0\0\x0d", 4) + "IHDR";
    for (const std::uint32_t v : {w, h})
        for (int s = 24; s >= 0; s -= 8) b += static_cast<char>((v >> s) & 0xFF);
    b += std::string("\x08\x06\0\0\0", 5);
    return b;
}

bool write(const std::string& path, std::string_view text) { return p::create_directories(p::parent_path(path)) && p::write_text(path, text); }

std::string read(const std::string& path) {
    std::string t;
    return p::read_text(path, t) ? t : std::string("<missing>");
}

[[maybe_unused]] std::string upper(std::string s) {
    for (char& c : s) if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    return s;
}

// A save hook that keeps the last saved record and stops the call at its `at`th save, before or after keeping that one.
struct Stop {
    int at = 0;
    bool keep = false;
    int calls = 0;
    bool hit = false;
    std::string stored;
};
bool stop_save(const p::IntegrationRecord& r, void* user) {
    Stop& s = *static_cast<Stop*>(user);
    if (++s.calls == s.at) {
        s.hit = true;
        if (s.keep) s.stored = p::integration_record_json(r);
        return false;
    }
    s.stored = p::integration_record_json(r);
    return true;
}

// One state per run: its roots and what the tree looks like before the add.
struct Scene {
    std::function<std::vector<std::string>()> snapshot;
    std::function<bool(p::IntegrationRecord&, std::string&)> add, remove;
};

// Stops the add at every save in turn, as a crash there would, then runs add and remove (or remove alone) from the record saved so far: the tree is as before.
void crash_at_every_step(const jage::test::TempDir& tmp, std::string_view tag, const std::function<Scene(const std::string&)>& make) {
    for (const bool keep : {false, true}) {
        for (const bool again : {true, false}) {
            int steps = 0;
            for (int step = 1; step < 64; ++step) {
                const Scene s = make(tmp.child(std::string(tag) + "-" + std::to_string(keep) + std::to_string(again) + "-" + std::to_string(step)));
                const std::vector<std::string> before = s.snapshot();
                Stop stop{step, keep, 0, false, p::integration_record_json({})};
                p::IntegrationRecord record;
                record.save = stop_save;
                record.save_user = &stop;
                std::string error;
                const bool done = s.add(record, error);
                if (!stop.hit) {
                    JAGE_CHECK(done && steps >= 2);
                    break;
                }
                ++steps;
                JAGE_CHECK(!done && has(error, "could not be saved"));
                p::IntegrationRecord stored;
                JAGE_CHECK(p::parse_integration_record(stop.stored, stored, error));
                error.clear();
                if (again) JAGE_CHECK(s.add(stored, error));
                const bool removed = s.remove(stored, error);
                if (!removed || !stored.entries.empty() || s.snapshot() != before) {
                    JAGE_CHECK(removed && stored.entries.empty() && s.snapshot() == before);
                    return;
                }
            }
        }
    }
}

struct EnvMap {
    std::map<std::string, std::string, std::less<>> values;
};
bool env_from(std::string_view name, std::string& value, void* user) {
    const auto& m = static_cast<const EnvMap*>(user)->values;
    const auto it = m.find(name);
    if (it == m.end()) return false;
    value = it->second;
    return true;
}

#if defined(_WIN32)
constexpr wchar_t kUninstall[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\";

std::wstring wide(std::string_view s) {
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    for (wchar_t& c : w) if (c == L'/') c = L'\\';
    return w;
}

std::string narrow(const wchar_t* w) {
    std::string out;
    for (; *w != 0; ++w) out += static_cast<char>(*w);
    return out;
}

// A value of the hive below `key`: text as text, REG_DWORD as digits, "<none>" when absent, "<no key>" without the key.
std::string hive_value(const std::string& hive, const std::wstring& key, const wchar_t* name, DWORD* type_out = nullptr) {
    HKEY root = nullptr;
    if (::RegLoadAppKeyW(wide(hive).c_str(), &root, KEY_ALL_ACCESS, 0, 0) != ERROR_SUCCESS) return "<no hive>";
    wchar_t text[2048] = {};
    DWORD size = sizeof text, type = 0;
    std::string out = "<none>";
    if (::RegGetValueW(root, key.c_str(), name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_RT_REG_DWORD | RRF_NOEXPAND, &type, text, &size) == ERROR_SUCCESS) {
        if (type_out != nullptr) *type_out = type;
        if (type == REG_DWORD) {
            DWORD v = 0;
            std::memcpy(&v, text, sizeof v);
            out = std::to_string(v);
        } else {
            out = narrow(text);
        }
    }
    HKEY k = nullptr;
    if (out == "<none>" && ::RegOpenKeyExW(root, key.c_str(), 0, KEY_READ, &k) != ERROR_SUCCESS) out = "<no key>";
    if (k != nullptr) ::RegCloseKey(k);
    ::RegCloseKey(root);
    return out;
}

bool set_hive_value(const std::string& hive, const std::wstring& key, const wchar_t* name, DWORD type, const std::wstring& text) {
    HKEY root = nullptr, k = nullptr;
    if (::RegLoadAppKeyW(wide(hive).c_str(), &root, KEY_ALL_ACCESS, 0, 0) != ERROR_SUCCESS) return false;
    bool ok = ::RegCreateKeyExW(root, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) == ERROR_SUCCESS;
    if (ok) ok = ::RegSetValueExW(k, name, 0, type, reinterpret_cast<const BYTE*>(text.c_str()), static_cast<DWORD>((text.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    if (k != nullptr) ::RegCloseKey(k);
    ::RegCloseKey(root);
    return ok;
}

std::wstring uninstall_key(const wchar_t* id) { return std::wstring(kUninstall) + id; }
#endif

}  // namespace

// The record keeps every change kind with what it wrote, and refuses another format or version, an unknown kind and an entry without a member its kind needs.
JAGE_TEST(integration, the_record_reads_back_what_it_wrote_and_refuses_other_formats) {
    p::IntegrationRecord r;
    const std::string sha(64, 'a');
    r.entries.push_back(entry(p::IntegrationGroup::Application, p::IntegrationChange::Directory, "/h/share/icons"));
    p::IntegrationEntry file = entry(p::IntegrationGroup::Application, p::IntegrationChange::File, "/h/share/applications/a.b.desktop");
    file.sha256 = sha;
    file.displaced = true;
    r.entries.push_back(file);
    p::IntegrationEntry link = entry(p::IntegrationGroup::Path, p::IntegrationChange::Link, "/h/.local/bin/jage");
    link.target = "/h/jage/current/bin/jage";
    link.pending = true;
    r.entries.push_back(link);
    p::IntegrationEntry block = entry(p::IntegrationGroup::Path, p::IntegrationChange::Block, "/h/.profile");
    block.created = true;
    block.newline = true;
    r.entries.push_back(block);
    p::IntegrationEntry key = entry(p::IntegrationGroup::Uninstall, p::IntegrationChange::RegistryKey, "Software\\X\\A");
    r.entries.push_back(key);
    p::IntegrationEntry value = entry(p::IntegrationGroup::Uninstall, p::IntegrationChange::RegistryValue, "Software\\X\\A");
    value.name = "DisplayName";
    value.type = 1;
    value.data = "41004200";
    value.previous_type = 1;
    value.previous_data = "4100";
    r.entries.push_back(value);
    p::IntegrationEntry item = entry(p::IntegrationGroup::Path, p::IntegrationChange::RegistryListItem, "Environment");
    item.name = "Path";
    item.item = "%LOCALAPPDATA%\\jage\\bin";
    item.created = true;
    r.entries.push_back(item);
    const std::string text = p::integration_record_json(r);
    p::IntegrationRecord back;
    std::string error;
    JAGE_CHECK(p::parse_integration_record(text, back, error));
    JAGE_CHECK(p::integration_record_json(back) == text && back.entries.size() == 7);
    JAGE_CHECK(back.entries[1].sha256 == sha && back.entries[1].displaced && back.entries[2].target == link.target && back.entries[2].pending);
    JAGE_CHECK(back.entries[3].created && back.entries[3].newline && !back.entries[4].created && back.entries[5].type == 1 && back.entries[5].data == "41004200");
    JAGE_CHECK(back.entries[5].previous_data == "4100" && back.entries[6].item == item.item && back.entries[6].created);
    const auto refused = [&](std::string_view json, std::string_view why) { return !p::parse_integration_record(json, back, error) && has(error, why); };
    JAGE_CHECK(refused(R"({"format": "jage-other", "version": 1, "entries": []})", "jage-integration"));
    JAGE_CHECK(refused(R"({"format": "jage-integration", "version": 2, "entries": []})", "version"));
    JAGE_CHECK(refused(R"({"format": "jage-integration", "version": 1, "entries": [{"group": "application", "change": "shortcut", "path": "/x"}]})", "entry 0"));
    JAGE_CHECK(refused(R"({"format": "jage-integration", "version": 1, "entries": [{"group": "application", "change": "file", "path": "/x"}]})", "sha256"));
    JAGE_CHECK(refused(R"({"format": "jage-integration", "version": 1, "entries": [{"group": "path", "change": "link", "path": "/x"}]})", "target"));
    JAGE_CHECK(refused(R"({"format": "jage-integration", "version": 1, "entries": [{"group": "uninstall", "change": "registry_value", "path": "K", "type": 1, "data": ""}]})", "name"));
    JAGE_CHECK(refused(R"({"format": "jage-integration", "version": 1, "entries": [{"group": "uninstall", "change": "registry_value", "path": "K", "name": "N", "type": 1, "data": "", "previous_type": 99, "previous_data": ""}]})",
                       "previous_type"));
    JAGE_CHECK(refused(R"({"format": "jage-integration", "version": 1, "entries": [{"group": "path", "change": "block", "path": "/x", "created": "yes"}]})", "boolean"));
    JAGE_CHECK(back.entries.size() == 7);
}

// The desktop entry quotes Exec and escapes values as the freedesktop specification's sections 4 and 7 say, and refuses what it cannot name.
JAGE_TEST(integration, the_desktop_entry_quotes_exec_and_escapes_its_values) {
    p::ApplicationEntry e;
    e.id = "io.jage.tool";
    e.name = " JAGE Tool";
    e.comment = "Engines\nand projects";
    e.target = "/opt/Si Fu/bin/jage-tool";
    e.arguments = {"open", "100%", "a\"b", "c\\d", "$HOME"};
    e.opened_types = {"inode/directory"};
    std::string text, error;
    JAGE_CHECK(p::detail::desktop_entry_text(e, "io.jage.tool", text, error));
    JAGE_CHECK(text == "[Desktop Entry]\nType=Application\nVersion=1.5\nName=\\sJAGE Tool\nComment=Engines\\nand projects\n"
                       R"(Exec="/opt/Si Fu/bin/jage-tool" open 100%% "a\\"b" "c\\\\d" "\\$HOME" %F)"
                       "\nIcon=io.jage.tool\nTerminal=false\nCategories=Development;\nMimeType=inode/directory;\n");
    // a program beside the entry: the shell looks it up from where the entry lies, and the window's class leads back to it
    p::ApplicationEntry beside;
    beside.id = "com.example.tide";
    beside.name = "Tide";
    beside.beside = "Tide 100%";
    beside.window_class = p::window_class_name(beside.beside);
    beside.arguments = {"--fast"};
    JAGE_CHECK(p::detail::desktop_entry_text(beside, beside.id, text, error));
    JAGE_CHECK(text == "[Desktop Entry]\nType=Application\nVersion=1.5\nName=Tide\n"
                       R"(Exec=sh -c "here=\\$(dirname \\"\\$(readlink -f \\"\\$1\\")\\") && shift && exec \\"\\$here/\\$0\\" \\"\\$@\\"" "Tide 100%%" %k --fast)"
                       "\nIcon=com.example.tide\nTerminal=false\nCategories=Development;\nStartupWMClass=Tide 100%\n");
    // Exec and StartupWMClass are ASCII and Name is UTF-8: the shell makes the name's other characters, and the class writes them out
    beside.name = beside.beside = "F\xC3\xA4hre 5%\\";
    beside.window_class = p::window_class_name(beside.beside);
    JAGE_CHECK(p::detail::desktop_entry_text(beside, beside.id, text, error));
    JAGE_CHECK(text == "[Desktop Entry]\nType=Application\nVersion=1.5\nName=F\xC3\xA4hre 5%\\\\\n"
                       R"(Exec=sh -c "here=\\$(dirname \\"\\$(readlink -f \\"\\$1\\")\\") && shift && exec \\"\\$here/\\$(printf %%b \\"\\$0\\")\\" \\"\\$@\\"" "F\\\\0303\\\\0244hre 5%%\\\\\\\\" %k --fast)"
                       "\nIcon=com.example.tide\nTerminal=false\nCategories=Development;\nStartupWMClass=F%C3%A4hre 5%\\\\\n");
    JAGE_CHECK(p::window_class_name("Tide's 2.0") == "Tide's 2.0" && p::window_class_name("\xE6\xBD\xAE") == "%E6%BD%AE" && p::window_class_name("a\x7F\t") == "a%7F%09" && p::window_class_name("") == "jage");
    beside.beside = "bin/Tide";
    JAGE_CHECK(!p::detail::desktop_entry_text(beside, "", text, error) && has(error, "no file name"));
    p::ApplicationEntry bad = e;
    bad.target = "/opt/a=b/jage-tool";
    JAGE_CHECK(!p::detail::desktop_entry_text(bad, "", text, error) && has(error, "'='"));
    bad.target = "bin/jage-tool";
    JAGE_CHECK(!p::detail::desktop_entry_text(bad, "", text, error) && has(error, "absolute"));
    bad = e;
    bad.id = "tool";
    JAGE_CHECK(!p::detail::desktop_entry_text(bad, "", text, error) && has(error, "reverse-DNS"));
    bad.id = "de/x.tool";
    JAGE_CHECK(!p::detail::desktop_entry_text(bad, "", text, error) && has(error, "reverse-DNS"));
    bad = e;
    bad.opened_types = {"inode;directory"};
    JAGE_CHECK(!p::detail::desktop_entry_text(bad, "", text, error) && has(error, "MIME"));
    bad = e;
    bad.comment = std::string("bell\x07");
    JAGE_CHECK(!p::detail::desktop_entry_text(bad, "", text, error) && has(error, "control character"));
    bad = e;
    bad.arguments = {std::string("esc\x1b")};
    JAGE_CHECK(!p::detail::desktop_entry_text(bad, "", text, error) && has(error, "control character"));
}

// Linux's entry in a temporary XDG tree: idempotent, a changed entry replaces the old one, a foreign file is kept aside, remove leaves the tree as it was.
JAGE_TEST(integration, the_desktop_entry_is_idempotent_reversible_and_keeps_foreign_files) {
    const jage::test::TempDir tmp("integration-xdg");
    const std::string share = tmp.child("share");
    p::IntegrationRoots roots;
    roots.applications = p::join(share, "applications");
    roots.icons = p::join(share, "icons");
    roots.register_with_system = false;
    JAGE_CHECK(write(p::join(roots.applications, "other.desktop"), "foreign") && write(p::join(roots.applications, "de.silentfuture.test.desktop"), "theirs"));
    JAGE_CHECK(write(tmp.child("icon-256.png"), png(256, 256)) && write(tmp.child("icon-48.png"), png(48, 48)) && write(tmp.child("wide.png"), png(64, 32)));
    JAGE_CHECK(write(tmp.child("icon-100.png"), png(100, 100)));
    std::uint32_t w = 0, h = 0;
    JAGE_CHECK(p::detail::png_size(tmp.child("wide.png"), w, h) && w == 64 && h == 32 && !p::detail::png_size(p::join(roots.applications, "other.desktop"), w, h));
    const std::vector<std::string> before = tree(share);

    p::ApplicationEntry e;
    e.id = "de.silentfuture.test";
    e.name = "JAGE Test";
    e.target = "/opt/jage/bin/jage-tool";
    e.icon = tmp.child("icon-256.png");
    p::IntegrationRecord record;
    std::string error;
    JAGE_CHECK(p::detail::xdg_add_application_entry(roots, e, record, error));
    const std::string desktop = p::join(roots.applications, "de.silentfuture.test.desktop");
    JAGE_CHECK(has(read(desktop), "Name=JAGE Test\n") && has(read(desktop), "Icon=de.silentfuture.test\n"));
    JAGE_CHECK(read(p::join(roots.icons, "hicolor/256x256/apps/de.silentfuture.test.png")) == png(256, 256));
    JAGE_CHECK(read(desktop + ".jage-previous") == "theirs" && read(p::join(roots.applications, "other.desktop")) == "foreign");
    const std::string first = p::integration_record_json(record);
    const std::vector<std::string> once = tree(share);
    p::FileInfo stamp;
    JAGE_CHECK(p::set_modified_time(desktop, 1'000'000'000'000'000'000) && p::stat(desktop, stamp));
    JAGE_CHECK(p::detail::xdg_add_application_entry(roots, e, record, error));
    p::FileInfo again;
    JAGE_CHECK(p::integration_record_json(record) == first && tree(share) == once && p::stat(desktop, again) && again.modified_ns == stamp.modified_ns);

    e.name = "JAGE Test Two";
    e.icon = tmp.child("icon-48.png");
    JAGE_CHECK(p::detail::xdg_add_application_entry(roots, e, record, error));
    JAGE_CHECK(has(read(desktop), "Name=JAGE Test Two\n") && read(desktop + ".jage-previous") == "theirs");
    JAGE_CHECK(!p::exists(p::join(roots.icons, "hicolor/256x256")) && read(p::join(roots.icons, "hicolor/48x48/apps/de.silentfuture.test.png")) == png(48, 48));
    const std::vector<std::string> twice = tree(share);
    e.icon = tmp.child("wide.png");
    JAGE_CHECK(!p::detail::xdg_add_application_entry(roots, e, record, error) && has(error, "square") && tree(share) == twice);
    e.icon = tmp.child("icon-100.png");
    JAGE_CHECK(!p::detail::xdg_add_application_entry(roots, e, record, error) && has(error, "100x100") && has(error, "16, 22, 24") && tree(share) == twice);

    p::IntegrationRecord stored;
    JAGE_CHECK(p::parse_integration_record(p::integration_record_json(record), stored, error));
    JAGE_CHECK(p::remove_application_entry(roots, stored, error) && stored.entries.empty());
    JAGE_CHECK(tree(share) == before);
    JAGE_CHECK(p::remove_application_entry(roots, stored, error));
}

// A record names its paths, so remove checks each against the roots it is given and against what was written: a tampered, foreign or stale entry touches nothing of the user's.
JAGE_TEST(integration, remove_touches_only_what_it_wrote_inside_its_roots) {
    const jage::test::TempDir tmp("integration-trust");
    const std::string share = p::normalize(tmp.child("share")), canary = p::normalize(tmp.child("canary.txt")), other = p::normalize(tmp.child("other.txt"));
    p::IntegrationRoots roots;
    roots.applications = p::join(share, "applications");
    roots.icons = p::join(share, "icons");
    roots.register_with_system = false;
    JAGE_CHECK(write(canary, "keep me") && write(other, "and me") && p::create_directories(roots.applications));
    const std::string sha(64, '0');
    const std::string tampered = R"({"format": "jage-integration", "version": 1, "entries": [)"
                                 R"({"group": "application", "change": "file", "path": ")" + canary + R"(", "sha256": ")" + sha + R"(", "previous": ")" + other + R"("},)"
                                 R"({"group": "application", "change": "file", "path": ")" + roots.applications + R"(/../../canary.txt", "sha256": ")" + sha + R"("},)"
                                 R"({"group": "application", "change": "link", "path": "relative/x.desktop", "target": "/"}]})";
    p::IntegrationRecord record;
    std::string error;
    JAGE_CHECK(p::parse_integration_record(tampered, record, error));
    JAGE_CHECK(!p::remove_application_entry(roots, record, error) && has(error, "outside the folders") && has(error, "normalized") && record.entries.size() == 3);
    JAGE_CHECK(read(canary) == "keep me" && read(other) == "and me");

    // a stale record: the user replaced the file the add wrote
    p::ApplicationEntry e;
    e.id = "de.silentfuture.test";
    e.name = "JAGE Test";
    e.target = "/opt/jage/bin/jage-tool";
    p::IntegrationRecord mine;
    JAGE_CHECK(p::detail::xdg_add_application_entry(roots, e, mine, error));
    const std::string desktop = p::join(roots.applications, "de.silentfuture.test.desktop");
    JAGE_CHECK(write(desktop, "[Desktop Entry]\nName=Mine\n"));
    p::IntegrationRecord stale = mine;
    JAGE_CHECK(p::remove_application_entry(roots, stale, error) && stale.entries.empty() && read(desktop) == "[Desktop Entry]\nName=Mine\n");
    // an add over the replaced file keeps it aside and remove puts it back; a second foreign file there is refused, naming both paths
    JAGE_CHECK(p::detail::xdg_add_application_entry(roots, e, mine, error) && read(desktop + ".jage-previous") == "[Desktop Entry]\nName=Mine\n");
    JAGE_CHECK(write(desktop, "a second one"));
    JAGE_CHECK(!p::detail::xdg_add_application_entry(roots, e, mine, error) && has(error, desktop + ".jage-previous") && read(desktop) == "a second one");
    JAGE_CHECK(p::remove_application_entry(roots, mine, error) && mine.entries.empty());
    JAGE_CHECK(read(desktop) == "a second one" && read(desktop + ".jage-previous") == "[Desktop Entry]\nName=Mine\n");
#if defined(_WIN32)
    roots.registry_hive = tmp.child("hive.dat");
    JAGE_CHECK(set_hive_value(roots.registry_hive, L"Software\\Canary", L"Value", REG_SZ, L"keep me"));
    const std::string foreign = R"({"format": "jage-integration", "version": 1, "entries": [)"
                                R"({"group": "uninstall", "change": "registry_value", "path": "Software\\Canary", "name": "Value", "type": 1, "data": "6b0065006500700020006d0065000000"},)"
                                R"({"group": "uninstall", "change": "registry_value", "path": "Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\X", "name": "Run", "type": 1, "data": ""}]})";
    p::IntegrationRecord registry;
    JAGE_CHECK(p::parse_integration_record(foreign, registry, error));
    error.clear();
    JAGE_CHECK(!p::remove_uninstall_entry(roots, registry, error) && has(error, "no key of its own") && has(error, "\"Run\"") && registry.entries.size() == 2);
    JAGE_CHECK(hive_value(roots.registry_hive, L"Software\\Canary", L"Value") == "keep me");
#endif
}

// A crash at any point of an add leaves a record the next add completes and the next remove undoes, a foreign file put back included.
JAGE_TEST(integration, a_crash_inside_an_add_is_repaired_by_the_next_run) {
    const jage::test::TempDir tmp("integration-crash");
    crash_at_every_step(tmp, "xdg", [](const std::string& base) {
        p::IntegrationRoots roots;
        roots.applications = p::join(base, "share/applications");
        roots.icons = p::join(base, "share/icons");
        roots.register_with_system = false;
        (void)write(p::join(roots.applications, "de.silentfuture.test.desktop"), "theirs");
        (void)write(p::join(base, "icon.png"), png(48, 48));
        p::ApplicationEntry e;
        e.id = "de.silentfuture.test";
        e.name = "JAGE Test";
        e.target = "/opt/jage/bin/jage-tool";
        e.icon = p::join(base, "icon.png");
        const std::string share = p::join(base, "share");
        return Scene{[share] { return tree(share); },
                     [roots, e](p::IntegrationRecord& r, std::string& error) { return p::detail::xdg_add_application_entry(roots, e, r, error); },
                     [roots](p::IntegrationRecord& r, std::string& error) { return p::remove_application_entry(roots, r, error); }};
    });
    crash_at_every_step(tmp, "shell", [](const std::string& base) {
        p::IntegrationRoots roots;
        roots.home = p::join(base, "home");
        roots.config = p::join(base, "home/.config");
        roots.register_with_system = false;
        (void)write(p::join(roots.home, ".profile"), "export A=1");
        (void)p::create_directories(p::join(roots.config, "fish"));
        const std::string home = roots.home;
        return Scene{[home] { return tree(home); },
                     [roots](p::IntegrationRecord& r, std::string& error) { return p::detail::shell_add_user_path(roots, {"/opt/jage/bin", {}}, p::detail::ShellStyle::MacOS, r, error); },
                     [roots](p::IntegrationRecord& r, std::string& error) { return p::remove_user_path(roots, r, error); }};
    });

    // the record lost after the foreign file was moved aside: the next add adopts the side file and remove puts it back
    p::IntegrationRoots roots;
    roots.applications = tmp.child("lost/applications");
    roots.register_with_system = false;
    const std::string desktop = p::join(p::normalize(roots.applications), "de.silentfuture.test.desktop");
    JAGE_CHECK(write(desktop, "theirs"));
    const std::vector<std::string> before = tree(tmp.child("lost"));
    p::ApplicationEntry e;
    e.id = "de.silentfuture.test";
    e.name = "JAGE Test";
    e.target = "/opt/jage/bin/jage-tool";
    Stop stop{2, false, 0, false, {}};
    p::IntegrationRecord record;
    record.save = stop_save;
    record.save_user = &stop;
    std::string error;
    JAGE_CHECK(!p::detail::xdg_add_application_entry(roots, e, record, error) && read(desktop + ".jage-previous") == "theirs" && !p::exists(desktop));
    p::IntegrationRecord lost;
    JAGE_CHECK(p::detail::xdg_add_application_entry(roots, e, lost, error) && lost.entries.size() == 1 && lost.entries[0].displaced);
    JAGE_CHECK(p::remove_application_entry(roots, lost, error) && tree(tmp.child("lost")) == before);
}

// The roots derive from the user's folders of the environment; a test hands its own lookup and changes nothing of the process.
JAGE_TEST(integration, the_default_roots_follow_the_users_folders) {
    const jage::test::TempDir tmp("integration-roots");
    const std::string home = p::normalize(tmp.path());
    EnvMap env;
#if defined(_WIN32)
    env.values["APPDATA"] = p::join(home, "Roaming");
    const p::IntegrationRoots r = p::detail::integration_roots_from(env_from, &env);
    JAGE_CHECK(r.applications.ends_with("/Start Menu/Programs") && p::is_absolute(r.applications) && r.registry_hive.empty() && r.register_with_system);
    JAGE_CHECK(p::default_integration_roots().applications == r.applications);
#elif (defined(__APPLE__) && TARGET_OS_OSX) || (defined(__linux__) && !defined(__ANDROID__))
    env.values["HOME"] = home;
    env.values["PATH"] = "/usr/bin:/bin";
    p::IntegrationRoots r = p::detail::integration_roots_from(env_from, &env);
    JAGE_CHECK(r.home == home && r.config == p::join(home, ".config") && r.search_path == "/usr/bin:/bin" && r.register_with_system);
    env.values["XDG_CONFIG_HOME"] = "relative/config";
    JAGE_CHECK(p::detail::integration_roots_from(env_from, &env).config == p::join(home, ".config"));
    env.values["XDG_CONFIG_HOME"] = p::join(home, "cfg");
    JAGE_CHECK(p::detail::integration_roots_from(env_from, &env).config == p::join(home, "cfg"));
#if defined(__APPLE__)
    JAGE_CHECK(r.applications.empty() && r.icons.empty() && r.user_bin.empty());
#else
    JAGE_CHECK(r.applications == p::join(home, ".local/share/applications") && r.icons == p::join(home, ".local/share/icons") && r.user_bin == p::join(home, ".local/bin"));
    env.values["XDG_DATA_HOME"] = "relative/data";
    JAGE_CHECK(p::detail::integration_roots_from(env_from, &env).applications == p::join(home, ".local/share/applications"));
    env.values["XDG_DATA_HOME"] = p::join(home, "data");
    r = p::detail::integration_roots_from(env_from, &env);
    JAGE_CHECK(r.applications == p::join(home, "data/applications") && r.icons == p::join(home, "data/icons"));
#endif
    env.values.erase("HOME");
    JAGE_CHECK(!p::detail::integration_roots_from(env_from, &env).home.empty());
#else
    JAGE_CHECK(p::detail::integration_roots_from(env_from, &env).applications.empty());
#endif
}

// This system's application entry in a temporary home: written, written again without a change, a foreign one kept aside, removed without a trace.
JAGE_TEST(integration, this_systems_application_entry_is_idempotent_and_reversible) {
    const jage::test::TempDir tmp("integration-app");
    p::IntegrationRoots roots;
    roots.register_with_system = false;
    p::IntegrationRecord record;
    std::string error;
    p::ApplicationEntry e;
    e.id = "de.silentfuture.test";
    e.name = "JAGE Test";
#if defined(__APPLE__) && TARGET_OS_OSX
    JAGE_CHECK(write(tmp.child("Applications/JAGE Test.app/Contents/Info.plist"), "the person's copy") && p::create_directory_link("JAGE Test.app", tmp.child("Applications/Linked.app")));
    const std::vector<std::string> before = tree(tmp.path());
    e.target = tmp.child("Applications/JAGE Test.app");
    JAGE_CHECK(p::add_application_entry(roots, e, record, error) && record.entries.empty() && tree(tmp.path()) == before);
    p::ApplicationEntry linked = e;
    linked.target = tmp.child("Applications/Linked.app");
    JAGE_CHECK(!p::add_application_entry(roots, linked, record, error) && has(error, "own copy"));
    p::ApplicationEntry not_bundle = e;
    not_bundle.target = tmp.child("Applications");
    JAGE_CHECK(!p::add_application_entry(roots, not_bundle, record, error) && has(error, "bundle"));
    JAGE_CHECK(p::remove_application_entry(roots, record, error) && tree(tmp.path()) == before);
#elif defined(_WIN32)
    roots.applications = tmp.child("Programs");
    JAGE_CHECK(p::create_directories(roots.applications));
    e.target = p::executable_path();
    e.arguments = {"open", "a b"};
    e.comment = "Engines and projects";
    const std::string lnk = p::join(p::normalize(roots.applications), "JAGE Test.lnk");
    JAGE_CHECK(write(lnk, "a foreign shortcut"));
    const std::vector<std::string> before = tree(roots.applications);
    JAGE_CHECK(p::add_application_entry(roots, e, record, error));
    p::detail::ShortcutFields fields;
    JAGE_CHECK(p::detail::read_shortcut(lnk, fields, error));
    JAGE_CHECK(::_stricmp(fields.target.c_str(), e.target.c_str()) == 0 && fields.arguments == "open \"a b\"" && fields.description == e.comment);
    JAGE_CHECK(read(lnk + ".jage-previous") == "a foreign shortcut");
    const std::string first = p::integration_record_json(record), bytes = read(lnk);
    JAGE_CHECK(p::add_application_entry(roots, e, record, error) && p::integration_record_json(record) == first && read(lnk) == bytes);
    p::IntegrationRoots spelled = roots;
    spelled.applications = upper(roots.applications);
    JAGE_CHECK(p::add_application_entry(spelled, e, record, error) && p::exists(lnk) && p::integration_record_json(record) == first);
    p::IntegrationRecord lost;
    JAGE_CHECK(p::add_application_entry(roots, e, lost, error) && read(lnk) == bytes && lost.entries.size() == 1 && lost.entries[0].displaced);
    bool in_mta = false;
    {
        jage::test::Thread mta([&] {
            p::IntegrationRecord threaded;
            std::string why;
            const HRESULT hr = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            p::ApplicationEntry other = e;
            other.name = "JAGE Test MTA";
            in_mta = SUCCEEDED(hr) && p::add_application_entry(roots, other, threaded, why) && p::remove_application_entry(roots, threaded, why) && threaded.entries.empty();
            if (SUCCEEDED(hr)) ::CoUninitialize();
        });
        mta.join();
    }
    JAGE_CHECK(in_mta);
    JAGE_CHECK(p::remove_application_entry(roots, record, error) && record.entries.empty() && tree(roots.applications) == before);
#elif defined(__linux__) && !defined(__ANDROID__)
    roots.applications = tmp.child("share/applications");
    roots.icons = tmp.child("share/icons");
    e.target = p::executable_path();
    JAGE_CHECK(p::add_application_entry(roots, e, record, error) && has(read(p::join(roots.applications, "de.silentfuture.test.desktop")), "Exec=" + e.target));
    JAGE_CHECK(p::remove_application_entry(roots, record, error) && !p::exists(tmp.child("share/applications")));
#else
    roots.applications = tmp.child("apps");
    e.target = p::executable_path();
    JAGE_CHECK(!p::add_application_entry(roots, e, record, error) && has(error, "no per-user application entries") && record.entries.empty());
#endif
#if defined(__APPLE__) || defined(_WIN32)
    // another spelling of the same folder on a volume that ignores case finds the entry it wrote and keeps it
    p::IntegrationRoots xdg;
    xdg.applications = p::normalize(tmp.child("share/applications"));
    xdg.register_with_system = false;
    p::ApplicationEntry plain = e;
    plain.target = "/opt/jage/bin/jage-tool";
    plain.arguments.clear();
    p::IntegrationRecord spelled_record;
    JAGE_CHECK(p::detail::xdg_add_application_entry(xdg, plain, spelled_record, error));
    const std::string desktop = p::join(xdg.applications, "de.silentfuture.test.desktop");
    if (p::exists(upper(desktop))) {
        xdg.applications = upper(xdg.applications);
        JAGE_CHECK(p::detail::xdg_add_application_entry(xdg, plain, spelled_record, error) && p::exists(desktop));
    }
    JAGE_CHECK(p::remove_application_entry(xdg, spelled_record, error) && spelled_record.entries.empty() && !p::exists(desktop));
#endif
}

// Linux after a desktop entry change: the icon theme's folder is touched and update-desktop-database runs when types are involved, never without the tool.
JAGE_TEST(integration, the_desktop_entry_refreshes_the_type_cache_and_the_icon_theme) {
#if !defined(_WIN32)
    const jage::test::TempDir tmp("integration-refresh");
    const std::string bin = p::normalize(tmp.child("bin")), log = p::normalize(tmp.child("tool.log"));
    JAGE_CHECK(write(p::join(bin, "update-desktop-database"), "#!/bin/sh\nset -eu\necho \"$@\" >> '" + log + "'\ntouch \"${2:?}/mimeinfo.cache\"\n") && p::set_executable(p::join(bin, "update-desktop-database")));
    p::IntegrationRoots roots;
    roots.applications = p::normalize(tmp.child("share/applications"));
    roots.icons = p::normalize(tmp.child("share/icons"));
    roots.search_path = "/nonexistent:" + bin;
    JAGE_CHECK(write(tmp.child("icon.png"), png(48, 48)));
    p::ApplicationEntry e;
    e.id = "de.silentfuture.test";
    e.name = "JAGE Test";
    e.target = "/opt/jage/bin/jage-tool";
    e.icon = tmp.child("icon.png");
    p::IntegrationRecord record;
    std::string error;
    JAGE_CHECK(p::detail::xdg_add_application_entry(roots, e, record, error) && !p::exists(log));
    const std::string hicolor = p::join(roots.icons, "hicolor");
    p::FileInfo old, now;
    JAGE_CHECK(p::set_modified_time(hicolor, 1'000'000'000'000'000'000) && p::stat(hicolor, old));
    e.opened_types = {"application/x-jage-project"};
    JAGE_CHECK(p::detail::xdg_add_application_entry(roots, e, record, error) && read(log) == "-q " + roots.applications + "\n");
    JAGE_CHECK(p::stat(hicolor, now) && now.modified_ns != old.modified_ns);
    JAGE_CHECK(p::remove_application_entry(roots, record, error) && read(log) == "-q " + roots.applications + "\n-q " + roots.applications + "\n");
    roots.search_path = "/nonexistent";
    JAGE_CHECK(p::detail::xdg_add_application_entry(roots, e, record, error) && p::remove_application_entry(roots, record, error));
#endif
}

// The PATH entry in shell start files: one block per file, added once, cut out to the byte with the user's edits around it kept; fish gets a file of its own.
JAGE_TEST(integration, the_path_block_is_added_once_and_cut_out_to_the_byte) {
    const jage::test::TempDir tmp("integration-path");
    p::IntegrationRoots roots;
    roots.home = p::normalize(tmp.child("home"));
    roots.config = p::join(roots.home, ".config");
    roots.register_with_system = false;
    const std::string profile = p::join(roots.home, ".profile"), zshenv = p::join(roots.home, ".zshenv"), fish = p::join(roots.config, "fish/conf.d/jage.fish");
    JAGE_CHECK(write(profile, "export A=1") && p::create_directories(p::join(roots.config, "fish")));
#if !defined(_WIN32)
    JAGE_CHECK(::chmod(profile.c_str(), 0600) == 0);
#endif
    const std::vector<std::string> before = tree(roots.home);
    const std::string dir = "/opt/Si'Fu/bin";
    const std::string block = p::detail::path_block_text(dir);
    JAGE_CHECK(block == "# >>> jage >>>\n# Written by JAGE Engine; removed with it. Changes inside this block are lost.\ncase \":${PATH}:\" in\n  *:'/opt/Si'\\''Fu/bin':*) ;;\n"
                        "  *) PATH=\"${PATH:+${PATH}:}\"'/opt/Si'\\''Fu/bin'; export PATH ;;\nesac\n# <<< jage <<<\n");
    p::IntegrationRecord record;
    std::string error;
    JAGE_CHECK(p::detail::shell_add_user_path(roots, {dir, {}}, p::detail::ShellStyle::MacOS, record, error));
    JAGE_CHECK(read(profile) == "export A=1\n" + block && read(zshenv) == block);
    JAGE_CHECK(read(fish) == "# Written by JAGE Engine; removed with it.\nif not contains -- '/opt/Si\\'Fu/bin' $PATH\n    set -gx PATH $PATH '/opt/Si\\'Fu/bin'\nend\n");
    const std::string first = p::integration_record_json(record);
    const std::vector<std::string> once = tree(roots.home);
    JAGE_CHECK(p::detail::shell_add_user_path(roots, {dir, {}}, p::detail::ShellStyle::MacOS, record, error) && p::integration_record_json(record) == first && tree(roots.home) == once);
#if !defined(_WIN32)
    struct ::stat st{};
    JAGE_CHECK(::stat(profile.c_str(), &st) == 0 && (st.st_mode & 0777) == 0600);
#endif
    JAGE_CHECK(write(profile, "# mine\n" + read(profile) + "alias ll='ls -l'\n"));
    p::IntegrationRecord stored;
    JAGE_CHECK(p::parse_integration_record(p::integration_record_json(record), stored, error));
    JAGE_CHECK(p::remove_user_path(roots, stored, error) && stored.entries.empty());
    JAGE_CHECK(read(profile) == "# mine\nexport A=1\nalias ll='ls -l'\n" && !p::exists(zshenv) && !p::exists(p::join(roots.config, "fish/conf.d")));

    JAGE_CHECK(write(profile, "export A=1\n# >>> jage >>>\nPATH=x\n"));
    record = {};
    JAGE_CHECK(!p::detail::shell_add_user_path(roots, {dir, {}}, p::detail::ShellStyle::MacOS, record, error) && has(error, profile + " line 2") && has(error, "no end line"));
    JAGE_CHECK(read(profile) == "export A=1\n# >>> jage >>>\nPATH=x\n");
    JAGE_CHECK(p::remove_user_path(roots, record, error) && record.entries.empty());
    JAGE_CHECK(write(profile, "export A=1") && tree(roots.home) == before);
    JAGE_CHECK(!p::detail::shell_add_user_path(roots, {"opt/bin", {}}, p::detail::ShellStyle::MacOS, record, error) && has(error, "absolute") && record.entries.empty());
}

// Linux: the programs get links in ~/.local/bin, and only a shell whose PATH lacks that folder gets the block; a start file kept as a link is rewritten through it.
JAGE_TEST(integration, the_linux_path_entry_links_the_programs_and_adds_the_folder_where_missing) {
#if !defined(_WIN32)
    const jage::test::TempDir tmp("integration-linux-path");
    p::IntegrationRoots roots;
    roots.home = p::normalize(tmp.child("home"));
    roots.user_bin = p::join(roots.home, ".local/bin");
    roots.config = p::join(roots.home, ".config");
    roots.login_shell = "/usr/bin/zsh";
    roots.search_path = "/usr/bin:/bin";
    roots.register_with_system = false;
    const std::string engine = p::normalize(tmp.child("engine/current/bin"));
    JAGE_CHECK(write(p::join(engine, "jage"), "program") && write(p::join(roots.home, ".bashrc"), "alias x=y\n") && write(tmp.child("dotfiles/zshenv"), "export Z=1\n"));
    JAGE_CHECK(p::create_directory_link(tmp.child("dotfiles/zshenv"), p::join(roots.home, ".zshenv")));
    const std::vector<std::string> before = tree(tmp.path());
    p::IntegrationRecord record;
    std::string error;
    JAGE_CHECK(p::detail::shell_add_user_path(roots, {engine, {"jage"}}, p::detail::ShellStyle::Linux, record, error));
    const std::string block = p::detail::path_block_text(roots.user_bin);
    JAGE_CHECK(p::resolved_path(p::join(roots.user_bin, "jage")) == p::resolved_path(p::join(engine, "jage")));
    JAGE_CHECK(read(p::join(roots.home, ".profile")) == block && read(p::join(roots.home, ".bashrc")) == "alias x=y\n" + block);
    JAGE_CHECK(p::is_link(p::join(roots.home, ".zshenv")) && read(tmp.child("dotfiles/zshenv")) == "export Z=1\n" + block);
    const std::string first = p::integration_record_json(record);
    JAGE_CHECK(p::detail::shell_add_user_path(roots, {engine, {"jage"}}, p::detail::ShellStyle::Linux, record, error) && p::integration_record_json(record) == first);
    roots.search_path = "/usr/bin:" + roots.user_bin;
    JAGE_CHECK(p::detail::shell_add_user_path(roots, {engine, {"jage"}}, p::detail::ShellStyle::Linux, record, error));
    JAGE_CHECK(!p::exists(p::join(roots.home, ".profile")) && read(p::join(roots.home, ".bashrc")) == "alias x=y\n" && p::is_link(p::join(roots.user_bin, "jage")));
    JAGE_CHECK(p::remove_user_path(roots, record, error) && record.entries.empty() && tree(tmp.path()) == before);
    JAGE_CHECK(!p::detail::shell_add_user_path(roots, {engine, {"../jage"}}, p::detail::ShellStyle::Linux, record, error) && has(error, "no program name"));
#endif
}

// The uninstall entry is Windows's alone: under a hive file in place of HKEY_CURRENT_USER it keeps a foreign value and puts it back; elsewhere nothing is written.
JAGE_TEST(integration, the_uninstall_entry_restores_what_was_there) {
    const jage::test::TempDir tmp("integration-uninstall");
    p::IntegrationRoots roots;
    roots.register_with_system = false;
    p::UninstallEntry u;
    u.id = "JAGE Test";
    u.display_name = "JAGE Test";
    u.display_version = "1.2.3";
    u.publisher = "SilentFuture";
    u.display_icon = "C:/Users/x/AppData/Local/jage/export/tool/current/JAGE Tool.exe";
    u.install_location = "C:/Users/x/AppData/Local/jage/export/tool/current";
    u.program = "C:/Users/x/AppData/Local/jage/export/tool/current/JAGE Tool.exe";
    u.uninstall_arguments = {"tool", "uninstall"};
    u.quiet_uninstall_arguments = {"tool", "uninstall", "--quiet"};
    u.estimated_size_kib = 1234;
    p::IntegrationRecord record;
    std::string error;
#if defined(_WIN32)
    roots.registry_hive = tmp.child("hive.dat");
    const std::wstring key = uninstall_key(L"JAGE Test");
    JAGE_CHECK(set_hive_value(roots.registry_hive, key, L"DisplayName", REG_SZ, L"Old"));
    JAGE_CHECK(p::add_uninstall_entry(roots, u, record, error));
    JAGE_CHECK(hive_value(roots.registry_hive, key, L"DisplayName") == "JAGE Test" && hive_value(roots.registry_hive, key, L"EstimatedSize") == "1234");
    JAGE_CHECK(hive_value(roots.registry_hive, key, L"NoModify") == "1" && hive_value(roots.registry_hive, key, L"NoRepair") == "1");
    JAGE_CHECK(hive_value(roots.registry_hive, key, L"UninstallString") == "\"C:\\Users\\x\\AppData\\Local\\jage\\export\\tool\\current\\JAGE Tool.exe\" tool uninstall");
    JAGE_CHECK(hive_value(roots.registry_hive, key, L"QuietUninstallString") == "\"C:\\Users\\x\\AppData\\Local\\jage\\export\\tool\\current\\JAGE Tool.exe\" tool uninstall --quiet");
    JAGE_CHECK(hive_value(roots.registry_hive, key, L"InstallLocation") == "C:\\Users\\x\\AppData\\Local\\jage\\export\\tool\\current");
    JAGE_CHECK(hive_value(roots.registry_hive, key, L"DisplayIcon") == "C:\\Users\\x\\AppData\\Local\\jage\\export\\tool\\current\\JAGE Tool.exe");
    const std::string first = p::integration_record_json(record);
    JAGE_CHECK(p::add_uninstall_entry(roots, u, record, error) && p::integration_record_json(record) == first);
    JAGE_CHECK(p::remove_uninstall_entry(roots, record, error) && record.entries.empty());
    JAGE_CHECK(hive_value(roots.registry_hive, key, L"DisplayName") == "Old" && hive_value(roots.registry_hive, key, L"DisplayVersion") == "<none>");

    // twice with an empty record, as after a lost state file: the second finds the first's key by its UninstallString and records nothing as earlier
    u.id = "JAGE Fresh";
    const std::wstring fresh = uninstall_key(L"JAGE Fresh");
    p::IntegrationRecord a, b;
    JAGE_CHECK(p::add_uninstall_entry(roots, u, a, error) && p::add_uninstall_entry(roots, u, b, error));
    JAGE_CHECK(p::remove_uninstall_entry(roots, b, error) && b.entries.empty() && hive_value(roots.registry_hive, fresh, L"DisplayName") == "<no key>");

    // a value changed by another program after the add stays, and so does the key the call made that now holds a foreign value
    JAGE_CHECK(p::add_uninstall_entry(roots, u, record, error));
    JAGE_CHECK(set_hive_value(roots.registry_hive, fresh, L"Publisher", REG_SZ, L"Someone") && set_hive_value(roots.registry_hive, fresh, L"Comments", REG_SZ, L"theirs"));
    JAGE_CHECK(p::remove_uninstall_entry(roots, record, error) && record.entries.empty());
    JAGE_CHECK(hive_value(roots.registry_hive, fresh, L"Publisher") == "Someone" && hive_value(roots.registry_hive, fresh, L"Comments") == "theirs" && hive_value(roots.registry_hive, fresh, L"DisplayName") == "<none>");

    crash_at_every_step(tmp, "uninstall", [&](const std::string& base) {
        p::IntegrationRoots r = roots;
        r.registry_hive = p::join(base, "hive.dat");
        (void)p::create_directories(base);
        (void)set_hive_value(r.registry_hive, key, L"DisplayName", REG_SZ, L"Old");
        p::UninstallEntry v = u;
        v.id = "JAGE Test";
        const std::string hive = r.registry_hive;
        return Scene{[hive, key] {
                         std::vector<std::string> out;
                         for (const wchar_t* n : {L"DisplayName", L"UninstallString", L"NoModify", L"NoRepair", L"DisplayVersion", L"Publisher", L"DisplayIcon", L"InstallLocation", L"QuietUninstallString", L"EstimatedSize"})
                             out.push_back(hive_value(hive, key, n));
                         return out;
                     },
                     [r, v](p::IntegrationRecord& rec, std::string& why) { return p::add_uninstall_entry(r, v, rec, why); },
                     [r](p::IntegrationRecord& rec, std::string& why) { return p::remove_uninstall_entry(r, rec, why); }};
    });
    u.id = "a\\b";
    JAGE_CHECK(!p::add_uninstall_entry(roots, u, record, error) && has(error, "registry key"));
#else
    roots.registry_hive = tmp.child("hive.dat");
    JAGE_CHECK(p::add_uninstall_entry(roots, u, record, error) && record.entries.empty() && !p::exists(roots.registry_hive));
    JAGE_CHECK(p::remove_uninstall_entry(roots, record, error));
#endif
}

// Windows's PATH entry: one element appended to the user's Path in its own type, an element another program added afterwards kept on remove.
JAGE_TEST(integration, the_windows_path_entry_appends_one_element_and_removes_only_it) {
#if defined(_WIN32)
    const jage::test::TempDir tmp("integration-winpath");
    p::IntegrationRoots roots;
    roots.registry_hive = tmp.child("hive.dat");
    roots.register_with_system = false;
    const std::string dir = p::normalize(tmp.child("jage/bin"));
    const char* const local_name = "LOCALAPPDATA";
    std::string local;
    const bool below_local = p::get_env(local_name, local) && !local.empty() && p::normalize(dir).size() > p::normalize(local).size() &&
                             ::_strnicmp(dir.c_str(), p::normalize(local).c_str(), p::normalize(local).size()) == 0;
    std::wstring item = wide(dir);
    if (below_local) item = L"%LOCALAPPDATA%" + item.substr(wide(p::normalize(local)).size());
    p::IntegrationRecord record;
    std::string error;
    JAGE_CHECK(p::add_user_path(roots, {dir, {}}, record, error));
    DWORD type = 0;
    JAGE_CHECK(hive_value(roots.registry_hive, L"Environment", L"Path", &type) == narrow(item.c_str()) && type == REG_EXPAND_SZ);
    const std::string first = p::integration_record_json(record);
    JAGE_CHECK(p::add_user_path(roots, {dir, {}}, record, error) && p::integration_record_json(record) == first);
    JAGE_CHECK(set_hive_value(roots.registry_hive, L"Environment", L"Path", REG_EXPAND_SZ, item + L";C:\\Other"));
    JAGE_CHECK(p::remove_user_path(roots, record, error) && record.entries.empty() && hive_value(roots.registry_hive, L"Environment", L"Path") == "C:\\Other");
    JAGE_CHECK(set_hive_value(roots.registry_hive, L"Environment", L"Path", REG_SZ, L"C:\\Tools;"));
    JAGE_CHECK(p::add_user_path(roots, {dir, {}}, record, error) && hive_value(roots.registry_hive, L"Environment", L"Path", &type) == "C:\\Tools;" + narrow(wide(dir).c_str()) && type == REG_SZ);
    JAGE_CHECK(p::remove_user_path(roots, record, error) && hive_value(roots.registry_hive, L"Environment", L"Path") == "C:\\Tools");
    JAGE_CHECK(set_hive_value(roots.registry_hive, L"Environment", L"Path", REG_SZ, L"C:\\Tools;\"" + wide(dir) + L"\\\""));
    JAGE_CHECK(p::add_user_path(roots, {dir, {}}, record, error) && record.entries.empty());
    JAGE_CHECK(!p::add_user_path(roots, {"C:/a;b", {}}, record, error) && has(error, "';'"));
    crash_at_every_step(tmp, "winpath", [&](const std::string& base) {
        p::IntegrationRoots r = roots;
        r.registry_hive = p::join(base, "hive.dat");
        (void)p::create_directories(base);
        (void)set_hive_value(r.registry_hive, L"Environment", L"Path", REG_EXPAND_SZ, L"C:\\Foreign");
        const std::string hive = r.registry_hive;
        return Scene{[hive] { return std::vector<std::string>{hive_value(hive, L"Environment", L"Path")}; },
                     [r, dir](p::IntegrationRecord& rec, std::string& why) { return p::add_user_path(r, {dir, {}}, rec, why); },
                     [r](p::IntegrationRecord& rec, std::string& why) { return p::remove_user_path(r, rec, why); }};
    });
#endif
}
