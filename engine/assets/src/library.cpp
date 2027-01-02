#include <algorithm>
#include <cstdio>
#include <cstring>

#include "jage/assets/http.hpp"
#include "jage/assets/library.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

namespace jage::assets {
namespace {

using core::json::Value;

void list_files(const std::string& dir, const std::string& rel, std::vector<std::string>& out) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) return;
    for (const platform::FileInfo& fi : entries) {
        if (fi.name.empty() || fi.name[0] == '.') continue;
        const std::string r = rel.empty() ? fi.name : rel + "/" + fi.name;
        if (fi.directory) list_files(platform::join(dir, fi.name), r, out); else out.push_back(r);
    }
}

Value header_json(const PackHeader& h) {
    core::json::Object o;
    o.emplace_back("format", Value("jage-pack"));
    o.emplace_back("version", Value(1));
    o.emplace_back("name", Value(h.name));
    o.emplace_back("revision", Value(h.revision));
    o.emplace_back("licence", Value(h.licence));
    o.emplace_back("description", Value(h.description));
    core::json::Object p;
    p.emplace_back("library", Value(h.provenance.library));
    p.emplace_back("entry", Value(h.provenance.entry));
    p.emplace_back("revision", Value(h.provenance.revision));
    o.emplace_back("provenance", Value(std::move(p)));
    core::json::Array es;
    for (const PackEntry& e : h.entries) { core::json::Object eo; eo.emplace_back("path", Value(e.path)); eo.emplace_back("size", Value(e.size)); eo.emplace_back("sha256", Value(e.sha256)); es.emplace_back(std::move(eo)); }
    o.emplace_back("entries", Value(std::move(es)));
    return Value(std::move(o));
}

bool header_from_json(const Value& v, PackHeader& h) {
    if (v.find("name") == nullptr || v.find("entries") == nullptr) return false;
    h.name = v.find("name")->as_string();
    if (const Value* x = v.find("revision")) h.revision = x->as_string();
    if (const Value* x = v.find("licence")) h.licence = x->as_string();
    if (const Value* x = v.find("description")) h.description = x->as_string();
    if (const Value* p = v.find("provenance")) { if (const Value* x = p->find("library")) h.provenance.library = x->as_string(); if (const Value* x = p->find("entry")) h.provenance.entry = x->as_string(); if (const Value* x = p->find("revision")) h.provenance.revision = x->as_string(); }
    for (const Value& e : v.find("entries")->as_array()) { PackEntry pe; if (const Value* x = e.find("path")) pe.path = x->as_string(); if (const Value* x = e.find("size")) pe.size = static_cast<std::uint64_t>(x->as_int()); if (const Value* x = e.find("sha256")) pe.sha256 = x->as_string(); h.entries.push_back(std::move(pe)); }
    return true;
}

bool has_control(std::string_view s) { return std::any_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; }); }
bool safe_path(std::string_view p, std::string& folded) {
    std::string error;
    return !has_control(p) && platform::fold_relative(p, folded, error);
}
// a pack name, a revision or an index file name: one file name, no separator, drive or parent step
bool file_name_ok(std::string_view s) { return !s.empty() && s != "." && s.find("..") == std::string_view::npos && s.find_first_of("/\\:") == std::string_view::npos && !has_control(s); }

}  // namespace

bool pack_folder(std::string_view folder, std::string_view name, std::string_view licence, std::string_view description, std::vector<std::uint8_t>& out, std::string& error) {
    if (!platform::is_directory(folder)) { error = "pack: not a folder"; return false; }
    if (licence.empty()) { error = "pack: a licence is required"; return false; }
    std::vector<std::string> files;
    list_files(std::string(folder), {}, files);
    std::sort(files.begin(), files.end());
    if (files.empty()) { error = "pack: the folder is empty"; return false; }
    PackHeader h;
    h.name = std::string(name);
    h.licence = std::string(licence);
    h.description = std::string(description);
    std::vector<std::uint8_t> data;
    core::Sha256Stream rev;
    for (const std::string& f : files) {
        std::vector<std::uint8_t> bytes;
        if (!platform::read_file(platform::join(std::string(folder), f), bytes)) { error = "pack: cannot read " + f; return false; }
        PackEntry e;
        e.path = f;
        e.size = bytes.size();
        e.sha256 = core::sha256(bytes).hex();
        rev.update(f);
        rev.update(e.sha256);
        h.entries.push_back(std::move(e));
        data.insert(data.end(), bytes.begin(), bytes.end());
    }
    h.revision = rev.finish().hex().substr(0, 16);
    const std::string header = core::json::write(header_json(h));
    out.assign(reinterpret_cast<const std::uint8_t*>("JAGEPCK1"), reinterpret_cast<const std::uint8_t*>("JAGEPCK1") + 8);
    const std::uint32_t hlen = static_cast<std::uint32_t>(header.size());
    out.insert(out.end(), reinterpret_cast<const std::uint8_t*>(&hlen), reinterpret_cast<const std::uint8_t*>(&hlen) + 4);
    out.insert(out.end(), header.begin(), header.end());
    out.insert(out.end(), data.begin(), data.end());
    return true;
}

bool read_pack_header(std::span<const std::uint8_t> pack, PackHeader& out, std::string& error) {
    out = PackHeader{};
    if (pack.size() < 12 || std::memcmp(pack.data(), "JAGEPCK1", 8) != 0) { error = "pack: bad signature"; return false; }
    std::uint32_t hlen;
    std::memcpy(&hlen, pack.data() + 8, 4);
    if (12 + static_cast<std::size_t>(hlen) > pack.size()) { error = "pack: truncated header"; return false; }
    Value v;
    core::json::ParseError err;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(pack.data() + 12), hlen), v, err) || !header_from_json(v, out)) { error = "pack: malformed header"; return false; }
    return true;
}

namespace {
bool unpack_into(std::span<const std::uint8_t> pack, const platform::ResolvedRoot* project, std::string_view dest, PackHeader& header, std::string& error) {
    if (!read_pack_header(pack, header, error)) return false;
    std::uint32_t hlen;
    std::memcpy(&hlen, pack.data() + 8, 4);
    // every path, range and hash is checked before the first file is written
    std::vector<std::span<const std::uint8_t>> data;
    std::vector<std::string> names;
    std::size_t p = 12 + static_cast<std::size_t>(hlen);
    for (const PackEntry& e : header.entries) {
        std::string folded;
        if (!safe_path(e.path, folded)) { error = "pack: unsafe path " + e.path; return false; }
        names.push_back(std::move(folded));
        if (e.size > pack.size() - p) { error = "pack: truncated data at " + e.path + " (offset " + std::to_string(p) + ", size " + std::to_string(e.size) + ", pack " + std::to_string(pack.size()) + ")"; return false; }
        const std::span<const std::uint8_t> bytes = pack.subspan(p, static_cast<std::size_t>(e.size));
        if (core::sha256(bytes).hex() != e.sha256) { error = "pack: hash mismatch for " + e.path; return false; }
        data.push_back(bytes);
        p += static_cast<std::size_t>(e.size);
    }
    for (std::size_t i = 0; i < data.size(); ++i) {
        const std::string joined = platform::join(dest, names[i]);
        if (project != nullptr) {
            std::string file;
            if (!project->write_file(joined, data[i], file, error, true)) { error = "pack: " + error; return false; }
            continue;
        }
        if (!platform::create_directories(std::string(platform::parent_path(joined))) || !platform::write_file(joined, data[i])) { error = "pack: cannot write " + header.entries[i].path + ": " + platform::write_failure(joined); return false; }
    }
    return true;
}
}  // namespace

bool unpack(std::span<const std::uint8_t> pack, std::string_view dest_dir, PackHeader& header, std::string& error) {
    return unpack_into(pack, nullptr, dest_dir, header, error);
}
bool unpack(std::span<const std::uint8_t> pack, const platform::ResolvedRoot& project, std::string_view dest, PackHeader& header, std::string& error) {
    return unpack_into(pack, &project, dest, header, error);
}

bool read_index(std::string_view json, std::vector<IndexEntry>& out) {
    Value v;
    core::json::ParseError err;
    if (!core::json::parse(json, v, err)) return false;
    const Value* packs = v.find("packs");
    if (packs == nullptr) return false;
    out.clear();
    for (const Value& p : packs->as_array()) {
        IndexEntry e;
        auto str = [&](const char* k, std::string& dst) { if (const Value* x = p.find(k)) dst = x->as_string(); };
        str("name", e.name); str("revision", e.revision); str("licence", e.licence); str("description", e.description); str("file", e.file); str("sha256", e.sha256);
        if (const Value* x = p.find("size")) e.size = static_cast<std::uint64_t>(x->as_int());
        out.push_back(std::move(e));
    }
    return true;
}

std::string write_index(std::span<const IndexEntry> entries) {
    core::json::Array arr;
    for (const IndexEntry& e : entries) {
        core::json::Object o;
        o.emplace_back("name", Value(e.name)); o.emplace_back("revision", Value(e.revision)); o.emplace_back("licence", Value(e.licence)); o.emplace_back("description", Value(e.description));
        o.emplace_back("file", Value(e.file)); o.emplace_back("size", Value(e.size)); o.emplace_back("sha256", Value(e.sha256));
        arr.emplace_back(std::move(o));
    }
    core::json::Object root;
    root.emplace_back("format", Value("jage-library"));
    root.emplace_back("version", Value(1));
    root.emplace_back("packs", Value(std::move(arr)));
    return core::json::write(Value(std::move(root))) + "\n";
}

bool library_publish(std::string_view library_dir, std::span<const std::uint8_t> pack, std::string& staged_file, std::string& error) {
    PackHeader h;
    if (!read_pack_header(pack, h, error)) return false;
    if (h.licence.empty()) { error = "publish: the pack has no licence"; return false; }
    if (!file_name_ok(h.name) || !file_name_ok(h.revision)) { error = "publish: the pack's name '" + h.name + "' or revision '" + h.revision + "' is not a file name"; return false; }
    const std::string staging = platform::join(std::string(library_dir), "staging");
    if (!platform::create_directories(staging)) { error = "publish: cannot create staging: " + platform::write_failure(staging); return false; }
    staged_file = platform::join(staging, h.name + "-" + h.revision + ".jagepack");
    if (!platform::write_file(staged_file, pack)) { error = "publish: cannot write the staged pack: " + platform::write_failure(staged_file); return false; }
    return true;
}

bool library_approve(std::string_view library_dir, std::string_view name, std::string_view revision, std::string& error) {
    if (!file_name_ok(name) || !file_name_ok(revision)) { error = "approve: the name '" + std::string(name) + "' or revision '" + std::string(revision) + "' is not a file name"; return false; }
    const std::string file = std::string(name) + "-" + std::string(revision) + ".jagepack";
    const std::string staged = platform::join(platform::join(std::string(library_dir), "staging"), file);
    std::vector<std::uint8_t> pack;
    if (!platform::read_file(staged, pack)) { error = "approve: nothing staged as " + file; return false; }
    PackHeader h;
    if (!read_pack_header(pack, h, error)) return false;
    if (h.name != name || h.revision != revision) { error = "approve: the staged pack calls itself " + h.name + " " + h.revision; return false; }
    const std::string final_path = platform::join(std::string(library_dir), file);
    if (std::string why; !platform::rename(staged, final_path, &why)) { error = "approve: cannot move the pack: " + why; return false; }
    std::vector<IndexEntry> entries;
    std::string text;
    if (platform::read_text(platform::join(std::string(library_dir), "index.json"), text)) (void)read_index(text, entries);
    entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const IndexEntry& e) { return e.name == name && e.revision == revision; }), entries.end());
    IndexEntry e;
    e.name = h.name; e.revision = h.revision; e.licence = h.licence; e.description = h.description; e.file = file; e.size = pack.size(); e.sha256 = core::sha256(pack).hex();
    entries.push_back(std::move(e));
    std::sort(entries.begin(), entries.end(), [](const IndexEntry& a, const IndexEntry& b) { return a.name != b.name ? a.name < b.name : a.revision < b.revision; });
    if (const std::string index = platform::join(std::string(library_dir), "index.json"); !platform::write_text(index, write_index(entries))) { error = "approve: cannot write the index: " + platform::write_failure(index); return false; }
    return true;
}

namespace {
bool is_url(std::string_view s) { return s.compare(0, 7, "http://") == 0 || s.compare(0, 8, "https://") == 0; }
// an index that came over https (the system trust store), from a folder or from this machine vouches for its packs; plain http from elsewhere does not
bool index_is_trusted(std::string_view url) {
    if (!is_url(url)) return true;
    http::Url u;
    return http::parse_url(url, u) && (u.secure || http::is_loopback_host(u.host));
}
bool fetch(std::string_view url, std::string_view file, std::vector<std::uint8_t>& out, std::string& error) {
    if (is_url(url)) {
        http::Response res;
        const std::string full = std::string(url) + "/" + std::string(file);
        if (full.starts_with("https://") && !platform::tls_available()) {
            error = "library: " + http::https_refusal("download index.json from " + std::string(url) + " and the pack file it names with a browser into one folder, and name that folder in place of the address");
            return false;
        }
        if (!http::request("GET", full, {}, res) || res.status != 200) { error = "library: cannot fetch " + full + http::https_lack(full, res.status); return false; }
        out = std::move(res.body);
        return true;
    }
    if (!platform::read_file(platform::join(std::string(url), std::string(file)), out)) { error = "library: cannot read " + std::string(file); return false; }
    return true;
}
}  // namespace

bool library_url_trusted(std::string_view url) noexcept { return index_is_trusted(url); }

std::string library_plain_http_refusal(std::string_view url) {
    return "library: " + std::string(url) + " is plain http to another machine, so its index cannot vouch for a pack: serve the library over https (--tls-p12), or pin the pack's SHA-256 from a trusted source (--sha256 or the panel's pin field)";
}

bool library_list(std::string_view url, std::vector<IndexEntry>& out, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!fetch(url, "index.json", bytes, error)) return false;
    if (!read_index(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), out)) { error = "library: malformed index"; return false; }
    return true;
}

bool library_fetch(std::string_view url, const IndexEntry& entry, std::vector<std::uint8_t>& pack, std::string& error) {
    if (!fetch(url, entry.file, pack, error)) return false;
    if (pack.size() != entry.size) { error = "library: pack size " + std::to_string(pack.size()) + " differs from the index (" + std::to_string(entry.size) + ")"; return false; }
    if (core::sha256(pack).hex() != entry.sha256) { error = "library: pack hash differs from the index"; return false; }
    return true;
}

bool library_import(std::string_view url, std::string_view name, std::string_view revision, const platform::ResolvedRoot& project, PackHeader& header, std::string& error, std::string_view pack_sha256) {
    if (pack_sha256.empty() && !index_is_trusted(url)) { error = library_plain_http_refusal(url); return false; }
    std::vector<IndexEntry> entries;
    if (!library_list(url, entries, error)) return false;
    const IndexEntry* pick = nullptr;
    for (const IndexEntry& e : entries) if (e.name == name && (revision.empty() || e.revision == revision)) { if (pick == nullptr || e.revision > pick->revision) pick = &e; }
    if (pick == nullptr) { error = "library: no pack " + std::string(name) + (revision.empty() ? "" : " at revision " + std::string(revision)); return false; }
    if (!file_name_ok(pick->name) || !file_name_ok(pick->file)) { error = "library: the index names the pack '" + pick->name + "' in file '" + pick->file + "', which is not a file name"; return false; }
    std::string pin(pack_sha256);
    for (char& c : pin) if (c >= 'A' && c <= 'F') c = static_cast<char>(c - 'A' + 'a');
    if (!pin.empty() && pick->sha256 != pin) { error = "library: the index's hash of " + pick->name + " " + pick->revision + " differs from the pinned SHA-256"; return false; }
    std::vector<std::uint8_t> pack;
    if (!library_fetch(url, *pick, pack, error)) return false;
    const std::string dest = "assets/library/" + pick->name;
    if (!unpack(pack, project, dest, header, error)) return false;
    if (header.licence.empty()) { error = "library: the pack carries no licence; the import refuses"; return false; }
    std::string file;
    const std::string licence = header.licence + "\n";
    if (!project.write_file(dest + "/.licence", std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(licence.data()), licence.size()), file, error)) { error = "library: " + error; return false; }
    core::json::Object prov;
    prov.emplace_back("library", Value(std::string(url)));
    prov.emplace_back("entry", Value(pick->name));
    prov.emplace_back("revision", Value(pick->revision));
    prov.emplace_back("sha256", Value(pick->sha256));
    const std::string provenance = core::json::write(Value(std::move(prov)));
    if (!project.write_file(dest + "/.provenance.json", std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(provenance.data()), provenance.size()), file, error)) { error = "library: " + error; return false; }
    header.sha256 = pick->sha256;
    return true;
}

bool library_import(std::string_view url, std::string_view name, std::string_view revision, std::string_view project_folder, PackHeader& header, std::string& error, std::string_view pack_sha256) {
    const platform::ResolvedRoot project{std::string(project_folder)};
    return library_import(url, name, revision, project, header, error, pack_sha256);
}

namespace {
int cmd_library(std::span<const std::string_view> args) {
    if (args.empty()) { std::fputs(core::usage_text(*core::find_command("library")).c_str(), stdout); return 2; }
    auto opt = [&](const char* k) -> std::string { for (std::size_t i = 0; i + 1 < args.size(); ++i) if (args[i] == k) return std::string(args[i + 1]); return {}; };
    const std::string_view sub = args[0];
    std::string error;
    if (sub == "pack" && args.size() > 1) {
        std::vector<std::uint8_t> out;
        if (!pack_folder(args[1], opt("--name").empty() ? std::string(platform::file_name(args[1])) : opt("--name"), opt("--licence"), opt("--description"), out, error)) { std::printf("%s\n", error.c_str()); return 1; }
        const std::string file = opt("--out").empty() ? std::string(platform::file_name(args[1])) + ".jagepack" : opt("--out");
        if (!platform::write_file(file, out)) { std::printf("cannot write %s: %s\n", file.c_str(), platform::write_failure(file).c_str()); return 1; }
        PackHeader h;
        (void)read_pack_header(out, h, error);
        std::printf("packed %s revision %s (%zu files, %zu bytes) to %s\n", h.name.c_str(), h.revision.c_str(), h.entries.size(), out.size(), file.c_str());
        return 0;
    }
    if (sub == "publish" && args.size() > 1) {
        std::vector<std::uint8_t> pack;
        std::string staged;
        if (!platform::read_file(args[1], pack) || !library_publish(opt("--library"), pack, staged, error)) { std::printf("%s\n", error.empty() ? "cannot read the pack" : error.c_str()); return 1; }
        std::printf("staged %s; review it, then: jage library approve <name> <revision> --library <dir>\n", staged.c_str());
        return 0;
    }
    if (sub == "approve" && args.size() > 2) {
        if (!library_approve(opt("--library"), args[1], args[2], error)) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("approved %s %s\n", std::string(args[1]).c_str(), std::string(args[2]).c_str());
        return 0;
    }
    if (sub == "list" && args.size() > 1) {
        std::vector<IndexEntry> entries;
        if (!library_list(args[1], entries, error)) { std::printf("%s\n", error.c_str()); return 1; }
        for (const IndexEntry& e : entries) std::printf("%-24s %s %-16s %llu bytes  %s\n", e.name.c_str(), e.revision.c_str(), e.licence.c_str(), static_cast<unsigned long long>(e.size), e.description.c_str());
        return 0;
    }
    if (sub == "import" && args.size() > 2) {
        PackHeader h;
        const std::string project = opt("--project").empty() ? platform::current_directory() : opt("--project");
        if (!platform::exists(platform::join(project, "project.json"))) {
            std::printf("%s is not a JAGE project (no project.json)\n", project.c_str());
            return 1;
        }
        if (!library_import(args[1], args[2], opt("--revision"), std::string_view(project), h, error, opt("--sha256"))) { std::printf("%s\n", error.c_str()); return 1; }
        std::printf("imported %s revision %s (%zu files, licence %s) into assets/library/%s; run jage assets scan\n", h.name.c_str(), h.revision.c_str(), h.entries.size(), h.licence.c_str(), h.name.c_str());
        return 0;
    }
    std::printf("unknown library subcommand\n");
    return 2;
}
}  // namespace
}  // namespace jage::assets

JAGE_COMMAND("library", "assets", "pack, publish, approve, list and import shared asset library packs", "pack <folder> --name <n> --licence <l> [--description <d>] --out <file> | publish <pack> --library <dir> | approve <name> <revision> --library <dir> "
             "| list <url|dir> | import <url|dir> <name> [--revision <r>] [--sha256 <pack hash>] --project <dir>", &jage::assets::cmd_library, None,
             {.values = "name licence description revision sha256", .paths = "out library project", .first = 2});
