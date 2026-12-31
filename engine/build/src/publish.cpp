// Publishing content patches to an origin (manual 28, "Content patches at an origin"; manual 33).
#include "jage/build/publish.hpp"

#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/pack.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

struct ContentEntry {
    std::string path;
    core::Sha256 hash;
    std::uint64_t size = 0;
};

bool hash_of(std::string_view hex, core::Sha256& out) {
    if (hex.size() != 64) return false;
    for (std::size_t i = 0; i < 32; ++i) {
        unsigned v = 0;
        if (std::sscanf(std::string(hex.substr(i * 2, 2)).c_str(), "%2x", &v) != 1) return false;
        out.bytes[i] = static_cast<std::uint8_t>(v);
    }
    return true;
}

bool is_url(std::string_view s) { return s.starts_with("http://") || s.starts_with("https://"); }

std::string origin_path(std::string_view origin, std::string_view file) {
    if (is_url(origin)) return std::string(origin) + (origin.ends_with("/") ? "" : "/") + std::string(file);
    return platform::join(origin, file);
}

bool list_folder(const std::string& root, const std::string& rel, std::vector<std::string>& out, std::string& error) {
    std::vector<platform::FileInfo> list;
    const std::string dir = rel.empty() ? root : platform::join(root, rel);
    if (!platform::list_directory(dir, list)) { error = "cannot read the folder " + dir + " to its end"; return false; }
    for (const platform::FileInfo& f : list) {
        if (f.name.starts_with(".")) continue;
        const std::string p = rel.empty() ? f.name : rel + "/" + f.name;
        if (!f.directory) out.push_back(p);
        else if (p != "cache" && p != "builds" && !list_folder(root, p, out, error)) return false;
    }
    return true;
}

std::string table_hash(const std::map<std::string, ContentEntry>& t) {
    core::Sha256Stream h;
    for (const auto& [path, e] : t) {
        h.update(path);
        h.update(e.hash.hex());
    }
    return h.finish().hex();
}

bool read_table(const Value& manifest, std::map<std::string, ContentEntry>& out, std::string& error) {
    const Value* content = manifest.find("content");
    if (content == nullptr || content->type() != core::json::Type::Array) { error = "the manifest has no content table"; return false; }
    out.clear();
    for (const Value& f : content->as_array()) {
        ContentEntry e;
        const Value* p = f.find("path");
        const Value* h = f.find("hash");
        std::string why;
        if (p == nullptr || h == nullptr || !hash_of(h->as_string(), e.hash) || !platform::fold_relative(p->as_string(), e.path, why)) { error = "the manifest's content table lists an entry badly"; return false; }
        if (const Value* s = f.find("size")) e.size = static_cast<std::uint64_t>(s->as_int());
        out[e.path] = e;
    }
    return true;
}

std::string identity_of(const Value& m, std::string_view key) {
    const Value* id = m.find("identity");
    const Value* v = id != nullptr ? id->find(key) : nullptr;
    return v != nullptr ? (v->type() == core::json::Type::String ? v->as_string() : std::to_string(v->as_int())) : std::string();
}

}  // namespace

bool write_folder_manifest(std::string_view folder, std::string_view out_dir, std::string_view seed_hex, std::uint64_t sequence, std::string& error) {
    SigningKey key = SigningKey::development();
    if (!seed_hex.empty() && !SigningKey::from_hex(seed_hex, key)) { error = "the signing key is 64 hex digits"; return false; }
    const std::string root = platform::normalize(folder);
    std::vector<std::string> files;
    if (!list_folder(root, "", files, error)) return false;
    std::sort(files.begin(), files.end());
    Array content;
    std::map<std::string, ContentEntry> table;
    for (const std::string& f : files) {
        std::vector<std::uint8_t> b;
        if (!platform::read_disk_file(platform::join(root, f), b)) { error = "cannot read " + f; return false; }
        ContentEntry e{f, core::sha256(b), b.size()};
        content.emplace_back(Object{{"path", Value(f)}, {"hash", Value(e.hash.hex())}, {"size", Value(e.size)}, {"pack", Value(-1)}});
        table[f] = e;
    }
    Object identity;
    identity.emplace_back("build", Value(""));
    identity.emplace_back("platform", Value(host_platform()));
    identity.emplace_back("runtime", Value(""));
    identity.emplace_back("code", Value(""));
    identity.emplace_back("content", Value(table_hash(table)));
    identity.emplace_back("sequence", Value(sequence));
    Object m;
    m.emplace_back("format", Value("jage-build"));
    m.emplace_back("version", Value(1));
    m.emplace_back("identity", Value(std::move(identity)));
    m.emplace_back("content", Value(std::move(content)));
    Value manifest(std::move(m));
    const std::string id = core::sha256(core::json::write(manifest)).hex();
    manifest.find("identity")->set("build", Value(id));
    const std::string text = core::json::write(manifest) + "\n";
    const std::string sig = key.sign_hex(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n";
    if (!platform::create_directories(out_dir) || !platform::write_text(platform::join(out_dir, "manifest.json"), text) || !platform::write_text(platform::join(out_dir, "manifest.sig"), sig)) { error = "cannot write the manifest into " + std::string(out_dir); return false; }
    return true;
}

bool publish_origin(std::string_view dir, std::string_view content_dir, std::string_view trusted_key, std::string_view origin, PublishReport& report, std::string& error) {
    JAGE_PROFILE_ZONE("persist.publish", "persist");
    std::vector<std::uint8_t> bytes;
    std::string sig;
    // a macOS client build keeps its manifest in its bundle
    const std::string folder = layout_directory(dir);
    const std::string mpath = platform::join(folder, "manifest.json"), spath = platform::join(folder, "manifest.sig");
    if (!platform::read_file(mpath, bytes) || !platform::read_text(spath, sig)) { error = "no manifest.json and manifest.sig in " + folder; return false; }
    while (!sig.empty() && (sig.back() == '\n' || sig.back() == '\r')) sig.pop_back();
    if (!verify_signature(trusted_key, bytes, sig)) { error = "the manifest does not verify against the trusted key"; return false; }
    Value m;
    core::json::ParseError pe;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), m, pe)) { error = "manifest.json: " + pe.message; return false; }
    std::map<std::string, ContentEntry> table;
    if (!read_table(m, table, error)) return false;
    report.build = identity_of(m, "build");
    std::unique_ptr<Content> content;
    if (const Value* packs = m.find("packs"); packs != nullptr && packs->type() == core::json::Type::Array && !packs->as_array().empty()) {
        for (const Value& p : packs->as_array())
            if (const Value* enc = p.find("encrypted"); enc != nullptr && enc->as_bool()) { error = "pack " + p.find("name")->as_string() + " is encrypted: its content patches as a store update, never from an origin"; return false; }
        content = std::make_unique<Content>();
        if (!content->open(dir, trusted_key, error)) return false;
    }
    std::set<std::string> done;
    const platform::ResolvedRoot content_root{std::string(content_dir)};
    for (const auto& [path, e] : table) {
        const std::string hex = e.hash.hex();
        if (!done.insert(hex).second) continue;
        ++report.packages;
        const std::string target = origin_path(origin, "packages/" + hex.substr(0, 2) + "/" + hex);
        if (platform::exists(target)) continue;
        std::vector<std::uint8_t> plain;
        if (content) { if (!content->read_hash(e.hash, plain, error)) return false; }
        else if (std::string file; !content_root.inside(path, file, error) || !platform::read_disk_file(file, plain)) { error = "cannot read " + path + " below " + std::string(content_dir) + (error.empty() ? std::string() : ": " + error); return false; }
        if (!(core::sha256(plain) == e.hash)) { error = path + " does not match its manifest hash"; return false; }
        if (!platform::create_directories(std::string(platform::parent_path(target))) || !platform::write_file(target, plain)) { error = "cannot write " + target; return false; }
        ++report.written;
        report.bytes_written += plain.size();
    }
    // the manifest goes last: an origin never names a package it does not hold
    if (!platform::create_directories(origin) || !platform::write_file(origin_path(origin, "manifest.json"), bytes) || !platform::write_text(origin_path(origin, "manifest.sig"), sig + "\n")) { error = "cannot write the manifest into " + std::string(origin); return false; }
    return true;
}


}  // namespace jage::build
