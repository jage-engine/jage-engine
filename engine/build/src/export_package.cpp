// Archives and feeds of export and engine packages (manual 28, "Export packages" and "Feeds"): the signed archive, its unpacking beside the installed
// folder, the folder feed's signed index with its generations and the packages it offers. Tool code only: a built player runs none of it.
#include "jage/build/export_package.hpp"

#include <algorithm>
#include <memory>
#include <set>

#include "json_members.hpp"
#include "package_internal.hpp"
#include "jage/build/package_feed.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/json.hpp"
#include "jage/core/semver.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"

namespace jage::build {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;
using detail::class_key;
using detail::held_keys;
using detail::hex64;
using detail::parse;
using detail::plain_name;
using detail::read_archive;
using detail::signature_line;
using detail::SignatureLine;
using detail::sweep_leftovers;
using detail::trimmed;
using detail::vendor_class;
using detail::verifying_key;

constexpr std::int64_t kFeedVersion = 2;
constexpr std::string_view kSeenFormat = "jage-export-feeds-seen";
constexpr std::string_view kNextSignature = "index.sig.next";
constexpr std::uint64_t kMaxManifestBytes = std::uint64_t{32} << 20;
constexpr std::uint64_t kMaxSignatureBytes = 512;
constexpr std::uint64_t kMaxIndexBytes = std::uint64_t{16} << 20;
constexpr std::uint64_t kMaxKeepListBytes = std::uint64_t{1} << 16;
constexpr std::uint64_t kMaxArchiveBytes = 0xFFFFFFFFu;  // a zip without zip64

// the manifest and its signature as stored, bounded: nothing of the signed content is inflated before its signature verifies
bool read_archive_meta(const ZipTree& tree, std::string_view archive, std::string& text, std::string& sig, std::string& error) {
    platform::FileInfo a, b;
    if (!tree.stat(kArchiveNames.manifest, a) || a.directory || !tree.stat(kArchiveNames.signature, b) || b.directory) {
        error = std::string(archive) + " is no export package: it holds no " + std::string(kArchiveNames.manifest) + " and " + std::string(kArchiveNames.signature);
        return false;
    }
    if (a.size > kMaxManifestBytes || b.size > kMaxSignatureBytes) { error = std::string(archive) + " holds a manifest or a signature larger than any package's: refused unread"; return false; }
    std::span<const std::uint8_t> ma, mb;
    std::shared_ptr<const void> keep_a, keep_b;
    if (!tree.map(kArchiveNames.manifest, ma, keep_a) || !tree.map(kArchiveNames.signature, mb, keep_b)) {
        error = std::string(archive) + " holds its manifest compressed, which is not read before its signature verifies: pack it again with this engine";
        return false;
    }
    text.assign(ma.begin(), ma.end());
    sig.assign(mb.begin(), mb.end());
    return true;
}

std::string feed_lock_path(const std::string& feed) { return platform::join(feed, "index.lock"); }

Value feed_json(std::string_view access, std::uint64_t generation, const std::vector<FeedEntry>& entries) {
    Array a;
    for (const FeedEntry& e : entries) {
        Object o{{"file", Value(e.file)}, {"kind", Value(e.kind)}, {"platform", Value(e.platform)}, {"class", Value(e.access)}, {"engine", Value(e.engine_version)}, {"commit", Value(e.engine_commit)}};
        if (!e.compatible_from.empty()) o.emplace_back("compatible", Value(Object{{"from", Value(e.compatible_from)}, {"below", Value(e.compatible_below)}}));
        if (e.kind == kKindEditor) o.emplace_back("editor_version", Value(e.editor_version));
        if (!e.part.empty()) o.emplace_back("part", Value(e.part));
        if (!e.modules.empty()) {
            Array modules;
            for (const std::string& m : e.modules) modules.emplace_back(m);
            o.emplace_back("modules", Value(std::move(modules)));
        }
        o.emplace_back("sequence", Value(e.sequence));
        o.emplace_back("size", Value(e.size));
        o.emplace_back("sha256", Value(e.sha256));
        if (e.kind == kKindEngine && !e.derivations.empty()) {
            Object derivs;
            for (const auto& [k, dv] : e.derivations) derivs.emplace_back(k, Value(dv));
            o.emplace_back("derivations", Value(std::move(derivs)));
        }
        a.emplace_back(std::move(o));
    }
    return Value(Object{{"format", Value(kArchiveNames.export_feed)}, {"version", Value(kFeedVersion)}, {"class", Value(std::string(access))}, {"generation", Value(generation)}, {"packages", Value(std::move(a))}});
}

// the entries of an index document, each checked; version 1 named no class and carried no signature
bool feed_entries(const Value& v, const std::string& where, std::int64_t& version, std::vector<FeedEntry>& out, std::string& error) {
    out.clear();
    std::string format;
    const Value* list = nullptr;
    if (!detail::object_at(v, where, error) || !detail::string_member(v, "format", where, format, error) || !detail::int_member(v, "version", where, version, error) ||
        !detail::array_member(v, "packages", where, list, error))
        return false;
    if (format != kArchiveNames.export_feed || (version != 1 && version != kFeedVersion)) { error = where + " is no " + std::string(kArchiveNames.export_feed) + " of version " + std::to_string(kFeedVersion); return false; }
    for (std::size_t i = 0; i < list->as_array().size(); ++i) {
        const Value& p = list->as_array()[i];
        const std::string at = where + " packages " + std::to_string(i);
        FeedEntry e;
        if (!detail::object_at(p, at, error) || !detail::string_member(p, "file", at, e.file, error) || !detail::string_member(p, "kind", at, e.kind, error) ||
            !detail::string_member(p, "platform", at, e.platform, error) || !detail::string_member(p, "class", at, e.access, error) ||
            !detail::string_member(p, "engine", at, e.engine_version, error) || !detail::string_member(p, "commit", at, e.engine_commit, error) ||
            !detail::size_member(p, "sequence", at, e.sequence, error) || !detail::size_member(p, "size", at, e.size, error) || !detail::string_member(p, "sha256", at, e.sha256, error))
            return false;
        if (const Value* c = p.find("compatible")) {
            if (!detail::string_member(*c, "from", at + " compatible", e.compatible_from, error) || !detail::string_member(*c, "below", at + " compatible", e.compatible_below, error)) return false;
        }
        e.part = detail::string_or_empty(p, "part");
        if (!detail::module_names(p, at, e.modules, error)) return false;
        if (const Value* derivs = p.find("derivations")) {
            if (!detail::object_at(*derivs, at + " derivations", error)) return false;
            for (const auto& [k, dv] : derivs->as_object()) {
                if (!dv.is_number() || dv.as_int() < 0) { error = at + " derivations." + k + " must be a non-negative integer"; return false; }
                e.derivations[k] = dv.as_int();
            }
        }
        if (e.kind == kKindEditor && !detail::string_member(p, "editor_version", at, e.editor_version, error)) return false;
        if (e.kind != kKindExport && e.kind != kKindEngine && e.kind != kKindEditor) { error = at + " is of the kind " + e.kind + ", expected editor, export or engine"; return false; }
        if (!feed_file_name_valid(e.file)) { error = at + " names the file " + e.file + ", which is not in the feed's folder"; return false; }
        if (!hex64(e.sha256)) { error = at + " has no SHA-256 of 64 hex digits"; return false; }
        out.push_back(std::move(e));
    }
    return true;
}

std::string seen_path(std::string_view home) { return platform::join(detail::package_home(home), "feeds-seen.json"); }

}  // namespace

namespace detail {

// the bytes of a file that is a zip of at most 4 GiB, read once: what is checked is what is used
bool read_archive(std::string_view archive, std::vector<std::uint8_t>& bytes, std::string& error) {
    if (platform::read_file_bounded(archive, kMaxArchiveBytes, bytes)) return true;
    error = "cannot read " + std::string(archive) + (platform::exists(archive) ? ", or it is larger than a package can be" : "");
    return false;
}

bool executable_magic(std::span<const std::uint8_t> b) {
    if (b.size() >= 2 && b[0] == '#' && b[1] == '!') return true;
    if (b.size() < 4) return false;
    const std::uint32_t big = (static_cast<std::uint32_t>(b[0]) << 24) | (static_cast<std::uint32_t>(b[1]) << 16) | (static_cast<std::uint32_t>(b[2]) << 8) | b[3];
    return big == 0x7F454C46u || big == 0xFEEDFACEu || big == 0xFEEDFACFu || big == 0xCEFAEDFEu || big == 0xCFFAEDFEu || big == 0xCAFEBABEu || big == 0xCAFEBABFu;
}

// executable on every system that marks it: an ELF or Mach-O binary or a script, read from its bytes, never from the packing host's file modes
bool executable_file(const std::string& file) {
    std::vector<std::uint8_t> bytes;
    return platform::read_file(file, bytes) && executable_magic(bytes);
}

// leftovers of a dead process beside `folder`: an earlier copy whose replacement never arrived goes back, the rest is deleted; a live process's are its own
void sweep_leftovers(const std::string& folder) {
    const std::string parent(platform::parent_path(folder)), name(platform::file_name(folder));
    std::vector<platform::FileInfo> siblings;
    if (!platform::list_directory(parent, siblings)) return;
    for (const platform::FileInfo& sb : siblings) {
        for (const char* kind : {".old-", ".partial-", ".removed-", ".next-"}) {
            const std::string prefix = "." + name + kind;
            if (!sb.name.starts_with(prefix)) continue;
            std::uint32_t pid = 0;
            const std::string digits = sb.name.substr(prefix.size());
            if (digits.empty() || digits.size() > 9 || digits.find_first_not_of("0123456789") != std::string::npos) continue;
            pid = static_cast<std::uint32_t>(std::stoul(digits));
            if (pid == platform::current_process_id() || platform::process_alive(pid)) continue;
            const std::string path = platform::join(parent, sb.name);
            if (std::string_view(kind) == ".next-") { if (platform::is_link(path)) (void)platform::remove_link(path); continue; }
            if (std::string_view(kind) == ".old-" && !platform::exists(folder) && !platform::is_link(folder) && platform::rename(path, folder)) continue;
            (void)platform::remove_directory(path);
        }
    }
}

// a folder of the package home taken out of the way in one rename, then removed: a failure leaves it whole, and a link is never followed
bool remove_aside(const std::string& folder, std::string& error) {
    sweep_leftovers(folder);
    const std::string aside = platform::join(std::string(platform::parent_path(folder)), "." + std::string(platform::file_name(folder)) + ".removed-" + std::to_string(platform::current_process_id()));
    (void)platform::remove_directory(aside);
    if (!platform::rename(folder, aside)) { error = "cannot remove " + folder + ": a file of it is in use"; return false; }
    if (!platform::remove_directory(aside)) { error = "removed " + folder + ", and its files in " + aside + " could not all be deleted"; return false; }
    return true;
}

std::vector<std::string> archive_components(const ExportManifest& m, const ZipTree& tree) {
    std::vector<std::string> out;
    platform::FileInfo info;
    for (const std::string& c : m.components)
        if (c == kKindEngine || std::any_of(m.files.begin(), m.files.end(), [&](const ExportFile& f) { return f.component == c && tree.stat(f.path, info); })) out.push_back(c);
    return out;
}

bool open_package_bytes(std::vector<std::uint8_t> archive_bytes, std::string_view archive, std::string_view key_file, std::string_view home, std::shared_ptr<ZipTree>& tree, ExportManifest& m,
                        std::string& signing, std::vector<std::string>& mismatches, std::string& error, const PlayerList* own, bool editor) {
    tree = std::make_shared<ZipTree>();
    const ListedPlayer* row = own != nullptr ? player_of_archive(*own, archive_bytes) : nullptr;
    if (!tree->open_owned(std::move(archive_bytes), "", error)) { error = std::string(archive) + ": " + error; return false; }
    std::string text, sig;
    if (!read_archive_meta(*tree, archive, text, sig, error)) return false;
    if (std::string engine; own != nullptr && listed_signature(sig, engine)) {
        if (!read_listed_manifest(text, engine, row, m, signing, error)) return false;
    } else if (!read_signed_manifest(text, sig, key_file, home, m, signing, error, editor)) {
        return false;
    }
    const ZipTree& t = *tree;
    // an entry is inflated only to the size its signed manifest names
    check_files(m, t.names(), archive_components(m, t), [&](const std::string& path, std::uint64_t size, std::vector<std::uint8_t>& bytes) {
        platform::FileInfo info;
        return t.stat(path, info) && info.size == size && t.read(path, bytes);
    }, mismatches);
    return true;
}

bool open_package(std::string_view archive, std::string_view key_file, std::string_view home, std::shared_ptr<ZipTree>& tree, ExportManifest& m, std::string& signing,
                  std::vector<std::string>& mismatches, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!read_archive(archive, bytes, error)) return false;
    return open_package_bytes(std::move(bytes), archive, key_file, home, tree, m, signing, mismatches, error);
}

bool read_archive_bytes(std::string_view archive, std::vector<std::uint8_t>& bytes, std::string& error) { return read_archive(archive, bytes, error); }
bool read_stored_manifest(const ZipTree& tree, std::string_view archive, std::string& text, std::string& signature, std::string& error) {
    return read_archive_meta(tree, archive, text, signature, error);
}
bool holds_manifest(const std::string& folder) { return platform::exists(platform::join(folder, std::string(kArchiveNames.manifest))); }
bool read_installed_manifest(const std::string& folder, std::string& text, std::string& signature) {
    return read_text_bounded(platform::join(folder, std::string(kArchiveNames.manifest)), kMaxManifestBytes, text) &&
           read_text_bounded(platform::join(folder, std::string(kArchiveNames.signature)), kMaxSignatureBytes, signature);
}
bool executable_bytes(std::span<const std::uint8_t> bytes) { return executable_magic(bytes); }
void sweep_aside(const std::string& folder) { sweep_leftovers(folder); }

bool keep_vendor_key(const ExportKey& key, std::string_view home, KeptKey& kept, std::string& error) {
    kept = KeptKey{};
    if (!vendor_class(key.access)) return true;
    if (!private_home(home, error)) return false;
    kept.path = key_path(package_home(home), key.access);
    const std::string text = write_export_key_file(key);
    if (platform::read_text(kept.path, kept.earlier) && kept.earlier == text) return true;
    kept.had = platform::exists(kept.path);
    kept.wrote = true;
    if (platform::create_directories(std::string(platform::parent_path(kept.path))) && platform::write_text(kept.path, text)) return true;
    error = "cannot keep the key in " + kept.path;
    return false;
}
void restore_vendor_key(const KeptKey& kept) {
    if (kept.wrote) (void)(kept.had ? platform::write_text(kept.path, kept.earlier) : platform::remove_file(kept.path));
}

std::string signature_text(const SigningKey& key, std::span<const std::uint8_t> bytes, std::string_view access) { return key.sign_hex(bytes) + " " + std::string(access) + "\n"; }

bool read_index_files(const std::string& folder, std::string& text, std::vector<std::string>& signatures, std::string& error, std::string_view index_name, std::string_view signature_name) {
    const std::string index = platform::join(folder, std::string(index_name));
    const std::string next_name = std::string(signature_name) + ".next";
    const auto read_bounded = [](const std::string& path, std::uint64_t max, std::string& out) {
        std::vector<std::uint8_t> b;
        if (!platform::read_file_bounded(path, max, b)) return false;
        out.assign(b.begin(), b.end());
        return true;
    };
    // the signatures read between two reads of one unchanged index belong to it or to the one a writer is putting in its place (index.sig.next)
    for (int attempt = 0; attempt < 5; ++attempt) {
        std::string first, again, sig, next;
        if (!read_bounded(index, kMaxIndexBytes, first)) { error = platform::exists(index) ? index + " is larger than an index can be" : "cannot read " + index; return false; }
        signatures.clear();
        // index.sig.next before index.sig: a writer's rename between the two reads leaves the new signature in one of them
        const bool has_next = read_bounded(platform::join(folder, next_name), kMaxSignatureBytes, next);
        if (read_bounded(platform::join(folder, std::string(signature_name)), kMaxSignatureBytes, sig)) signatures.push_back(sig);
        if (has_next) signatures.push_back(next);
        if (read_bounded(index, kMaxIndexBytes, again) && again == first) { text = std::move(first); return true; }
        platform::sleep_ns(20000000);
    }
    error = index + " changes faster than it can be read";
    return false;
}

bool package_signing_key(std::string_view access, std::string_view given, SigningKey& key, std::string& signing, std::string& error, std::string_view kind) {
    const std::string variable = kind == kKindPackage ? "JAGE_PACKAGE_SIGNING_KEY" : "JAGE_EXPORT_SIGNING_KEY";
    std::string seed(given);
    const bool set = !seed.empty() || (platform::get_env(variable, seed) && !seed.empty());
    if (set && !SigningKey::from_hex(seed, key)) { error = "the signing key is 64 hex digits (an Ed25519 seed)"; return false; }
    if (!set && vendor_class(access)) { error = "a package of " + std::string(access) + " is signed with that vendor class's key, which no engine holds: set " + variable + " in the vendor's own pipeline"; return false; }
    if (!set) key = export_development_key(kind, access);
    if (vendor_class(access)) { signing = "vendor"; return true; }
    ExportKey trusted;
    (void)engine_export_key(kind, access, trusted);
    if (key.public_hex() != trusted.public_key) {
        error = "this engine trusts " + trusted.public_key + " for the " + std::string(access) + " class and would not install a package signed with " + key.public_hex() + ": sign with the class's key";
        return false;
    }
    signing = trusted.development ? "development" : "release";
    return true;
}

static std::string signer(const ExportManifest& m) {
    return m.editor_key.empty() ? m.access : m.access + " editor:" + m.editor_key;
}

bool write_package(ExportManifest& m, std::vector<PackageSource> sources, const SigningKey& key, const std::string& archive, ExportPackResult& out, std::string& error,
                   std::string_view in_place_of_signature) {
    std::sort(sources.begin(), sources.end(), [](const PackageSource& a, const PackageSource& b) { return a.path < b.path; });
    std::vector<ZipEntry> entries;
    entries.reserve(sources.size() + 2);
    // the manifest stored, not deflated: a reader verifies its signature before it inflates or parses anything
    entries.push_back(ZipEntry{std::string(kArchiveNames.manifest), {}, false});
    entries.push_back(ZipEntry{std::string(kArchiveNames.signature), {}, false});
    m.files.clear();
    for (const PackageSource& s : sources) {
        ZipEntry e{s.path, {}, true, s.executable};
        if (!platform::read_file(s.file, e.data)) { error = "cannot read " + s.file; return false; }
        m.files.push_back(ExportFile{e.name, e.data.size(), hash_hex(e.data), s.component, s.executable});
        entries.push_back(std::move(e));
    }
    const std::string text = write_export_manifest(m);
    entries[0].data.assign(text.begin(), text.end());
    const std::string sig = in_place_of_signature.empty() ? signature_text(key, entries[0].data, signer(m)) : std::string(in_place_of_signature);
    entries[1].data.assign(sig.begin(), sig.end());
    std::vector<std::uint8_t> zip;
    if (!write_zip(entries, zip, error)) return false;
    out.archive = archive;
    out.size = zip.size();
    out.sha256 = hash_hex(zip);
    out.manifest_sha256 = hash_hex(entries[0].data);
    if (!platform::create_directories(std::string(platform::parent_path(archive))) || !platform::write_file(archive, zip)) { error = "cannot write " + archive; return false; }
    return true;
}

std::string feed_file_name(const ExportManifest& m, std::string_view part) {
    const std::string tail = m.engine_version + "+" + m.engine_commit + std::string(kArchiveNames.export_ending);
    if (m.kind == kKindEditor) return "editor-" + m.platform + "-" + m.editor_version + "-" + tail;
    return m.kind == kKindEngine ? "engine-" + m.system + "-" + (part.empty() ? std::string() : std::string(part) + "-") + tail : m.platform + "-" + tail;
}

// a publisher's feed: its index verified with the key that signs the next one, with its signature or the one a writer left before its last step; empty without an index
bool read_own_feed(const std::string& feed, std::string_view packing, const SigningKey& key, std::vector<FeedEntry>& entries, std::uint64_t& generation, std::string& access,
                   std::string& error) {
    entries.clear();
    generation = 0;
    access.clear();
    const std::string index = platform::join(feed, std::string(kExportIndex));
    if (!platform::exists(index)) return true;
    std::string text;
    std::vector<std::string> sigs;
    if (!read_index_files(feed, text, sigs, error)) return false;
    // the class its signature names refuses a package of another class before anything is verified or written
    const std::string named = sigs.empty() ? std::string() : signature_line(sigs.front()).access;
    if (!named.empty() && named != packing) { error = "the feed " + feed + " is the feed of class " + named + ": a package of " + std::string(packing) + " goes into a feed of its own class"; return false; }
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    if (std::none_of(sigs.begin(), sigs.end(), [&](const std::string& sg) { return verify_signature(key.public_hex(), bytes, signature_line(sg).hex); })) {
        if (text.find("\"class\"") == std::string::npos) {
            error = "the feed " + feed + " has an unsigned index of version 1, which no writer adopts: move its archives out, remove index.json and add them again with jage export add";
            return false;
        }
        // the feed of another class, told by the class key that does verify it
        for (const ExportKey& k : held_keys({}, package_home({})))
            if (k.access != packing && std::any_of(sigs.begin(), sigs.end(), [&](const std::string& sg) { return verify_signature(k.public_key, bytes, signature_line(sg).hex); })) {
                error = "the feed " + feed + " is the feed of class " + k.access + ": a package of " + std::string(packing) + " goes into a feed of its own class";
                return false;
            }
        error = "the index of the feed " + feed + " does not verify with the key that signs this package (" + key.public_hex().substr(0, 16) + "...): it was changed, or the feed is of another key";
        return false;
    }
    Value v;
    std::int64_t version = 0;
    if (!parse(text, v, index, error) || !feed_entries(v, index, version, entries, error)) return false;
    if (version != kFeedVersion) { error = "the feed " + feed + " has an index of version " + std::to_string(version) + ", which no writer adopts"; return false; }
    if (!detail::string_member(v, "class", index, access, error) || !detail::size_member(v, "generation", index, generation, error)) return false;
    for (const FeedEntry& e : entries)
        if (e.access != access) { error = "the feed " + feed + " holds packages of " + access + " and of " + e.access + ": a feed holds one class"; return false; }
    return true;
}

bool lock_feed(const std::string& feed, platform::FileLock& lock, std::string& error) {
    for (int i = 0; i < 50; ++i) {
        if (lock.acquire(feed_lock_path(feed))) return true;
        platform::sleep_ns(100000000);
    }
    error = "another publisher writes the feed " + feed + " (it holds " + feed_lock_path(feed) + ")";
    return false;
}

// a version without a prerelease: a release tag's commit alone has one
bool released_version(std::string_view version) {
    core::SemVer v;
    return core::parse_semver(version.substr(0, version.find('+')), v) && v.prerelease.empty();
}

// the commits of the feed's keep list after those already in `commits`; a feed without the file adds none
bool read_keep_list(const std::string& feed, std::vector<std::string>& commits, std::string& error) {
    const std::string path = platform::join(feed, std::string(kFeedKeepList));
    if (!platform::exists(path) && !platform::is_link(path)) return true;
    std::vector<std::uint8_t> bytes;
    if (platform::is_directory(path) || !platform::read_file_bounded(path, kMaxKeepListBytes, bytes)) { error = path + " does not read as a text file of at most 64 KiB"; return false; }
    std::string_view rest(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    for (std::size_t number = 1; !rest.empty(); ++number) {
        const std::size_t end = rest.find('\n');
        std::string_view line = rest.substr(0, end);
        rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
        line = line.substr(0, line.find('#'));
        const std::size_t first = line.find_first_not_of(" \t\r");
        if (first == std::string_view::npos) continue;
        line = line.substr(first, line.find_last_not_of(" \t\r") - first + 1);
        if (!feed_keep_commit_valid(line)) { error = "line " + std::to_string(number) + " of " + path + " names no commit (7 to 40 lower-case hex digits, with engine modules -m and 12 more)"; return false; }
        commits.emplace_back(line);
    }
    return true;
}

bool feed_put(const std::string& feed, const std::string& file, const ExportManifest& m, std::string_view part, std::uint64_t size, const std::string& sha256, std::uint32_t keep,
              std::span<const std::string> keep_commits, const SigningKey& key, FeedEntry& added, FeedPruned& pruned, std::string& error) {
    for (const std::string& c : keep_commits)
        if (!feed_keep_commit_valid(c)) { error = "a commit to keep is written as 7 to 40 lower-case hex digits, with engine modules -m and 12 more"; return false; }
    platform::FileLock lock;
    if (!lock_feed(feed, lock, error)) return false;
    std::vector<FeedEntry> entries;
    std::uint64_t generation = 0;
    const std::string index = platform::join(feed, std::string(kExportIndex)), signature = platform::join(feed, std::string(kExportIndexSignature)),
                      next = platform::join(feed, std::string(kNextSignature));
    std::string access;
    if (!read_own_feed(feed, m.access, key, entries, generation, access, error)) return false;
    if (!access.empty() && access != m.access) { error = "the feed " + feed + " is the feed of class " + access + ": a package of " + m.access + " goes into a feed of its own class"; return false; }
    std::uint64_t sequence = 0;
    for (const FeedEntry& e : entries) sequence = std::max(sequence, e.sequence);
    // a part's archive may be named for more engines than this one, and an engine packed again names another archive of a part
    const std::string of = m.kind == kKindEngine ? feed_system(m.system, m.engine_commit) + (part.empty() ? std::string() : "-" + std::string(part)) : m.platform;
    std::set<std::string> gone;
    std::erase_if(entries, [&](const FeedEntry& e) {
        if (e.engine_commit != m.engine_commit || (e.file != file && (part.empty() || e.kind != m.kind || e.platform != of))) return false;
        gone.insert(e.file);
        return true;
    });
    added = FeedEntry{file, m.kind, of, m.access, m.engine_version, m.engine_commit, m.compatible_from, m.compatible_below, sha256, size, sequence + 1, std::string(part), m.modules, m.derivations, m.editor_version};
    entries.push_back(added);
    std::vector<std::string> commits(keep_commits.begin(), keep_commits.end());
    std::string unread;
    if (keep > 0 && !read_keep_list(feed, commits, unread)) {
        pruned.warning = "nothing left the feed " + feed + ": " + unread + ", so the commits to keep are not known";
    } else if (keep > 0) {
        // the newest `keep` of the new package's kind and platform stay, counted apart by the engine's modules, releases and kept commits beside them
        const auto plain = [](const FeedEntry& e) { return engine_modules_part(e.engine_commit).empty(); };
        std::vector<const FeedEntry*> same;
        for (const FeedEntry& e : entries) if (e.kind == added.kind && e.platform == added.platform && e.modules == added.modules && plain(e) == plain(added)) same.push_back(&e);
        std::sort(same.begin(), same.end(), [](const FeedEntry* a, const FeedEntry* b) { return a->sequence > b->sequence; });
        std::set<std::uint64_t> dropped;
        std::size_t counted = 0;
        for (std::size_t i = 0; i < same.size(); ++i) {
            const FeedEntry& e = *same[i];
            if (released_version(e.engine_version) || std::any_of(commits.begin(), commits.end(), [&](const std::string& c) { return commit_pin_names(e.engine_commit, c); })) {
                const bool told = std::any_of(pruned.kept.begin(), pruned.kept.end(), [&](const FeedEntry& k) { return k.sequence == e.sequence; });
                if (i >= keep && !told) pruned.kept.push_back(e);
                continue;
            }
            if (counted++ < keep) continue;
            gone.insert(e.file);
            dropped.insert(e.sequence);
            pruned.dropped.push_back(e);
        }
        std::erase_if(entries, [&](const FeedEntry& e) { return dropped.count(e.sequence) != 0; });
    }
    for (const FeedEntry& e : entries) gone.erase(e.file);
    std::sort(entries.begin(), entries.end(), [](const FeedEntry& a, const FeedEntry& b) { return a.file != b.file ? a.file < b.file : a.engine_commit < b.engine_commit; });
    const std::string text = core::json::write(feed_json(m.access, generation + 1, entries));
    const std::string sig = signature_text(key, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), signer(m));
    // the new signature beside the old one, the index, then the signature in place: a reader or a writer after a crash finds a pair that verifies
    if (!platform::write_text(next, sig)) { error = "cannot write " + next; return false; }
    if (!platform::write_text(index, text)) { (void)platform::remove_file(next); error = "cannot write " + index; return false; }
    // a copy of it replaces index.sig (a target readers hold open included), so index.sig.next stays until index.sig verifies the index
    const std::string temp = platform::temp_sibling(signature);
    if (!platform::write_text(temp, sig) || !platform::replace_file(temp, signature)) { error = "cannot replace " + signature + ": the feed reads with " + next + " until the next write"; return false; }
    (void)platform::remove_file(next);
    // archives the index no longer names go last, when no reader is sent to them
    for (const std::string& g : gone) (void)platform::remove_file(platform::join(feed, g));
    sweep_feed_symbols(feed, entries);
    return true;
}

std::vector<std::string> pruned_lines(const FeedPruned& pruned) {
    std::vector<std::string> out;
    const auto name = [](const FeedEntry& e) { return e.kind + " " + e.platform + " of commit " + e.engine_commit + " (" + e.file + ")"; };
    for (const FeedEntry& e : pruned.dropped) out.push_back("dropped " + name(e));
    for (const FeedEntry& e : pruned.kept) out.push_back("kept " + name(e) + (released_version(e.engine_version) ? ": " + e.engine_version + " is a released version" : std::string(": its commit is one to keep")));
    if (!pruned.warning.empty()) out.push_back("warning: " + pruned.warning);
    return out;
}

void add_pruned_json(Object& to, const FeedPruned& pruned) {
    const auto list = [](const std::vector<FeedEntry>& entries) {
        Array out;
        for (const FeedEntry& e : entries) out.emplace_back(Object{{"file", Value(e.file)}, {"kind", Value(e.kind)}, {"platform", Value(e.platform)}, {"commit", Value(e.engine_commit)}});
        return out;
    };
    Array warnings;
    if (!pruned.warning.empty()) warnings.emplace_back(pruned.warning);
    to.emplace_back("dropped", Value(list(pruned.dropped)));
    to.emplace_back("kept", Value(list(pruned.kept)));
    to.emplace_back("warnings", Value(std::move(warnings)));
}

void sweep_feed_symbols(const std::string& feed, const std::vector<FeedEntry>& entries) {
    std::vector<platform::FileInfo> files;
    if (!platform::list_directory(feed, files)) return;
    for (const platform::FileInfo& f : files) {
        const std::size_t plus = f.name.rfind('+'), dot = f.name.rfind('.');
        if (f.directory || !f.name.starts_with(kSymbolsArchive) || plus == std::string::npos || dot == std::string::npos || dot < plus) continue;
        const std::string commit = f.name.substr(plus + 1, dot - plus - 1);
        if (std::none_of(entries.begin(), entries.end(), [&](const FeedEntry& e) { return e.kind == kKindEngine && e.engine_commit == commit; })) (void)platform::remove_file(platform::join(feed, f.name));
    }
}

bool check_feed_class(const std::string& feed, std::string_view access, const SigningKey& key, std::string& error) {
    std::string held;
    std::vector<FeedEntry> entries;
    std::uint64_t generation = 0;
    if (!read_own_feed(feed, access, key, entries, generation, held, error)) return false;
    if (held.empty() || held == access) return true;
    error = "the feed " + feed + " is the feed of class " + held + ": a package of " + std::string(access) + " goes into a feed of its own class";
    return false;
}

bool feed_archive(const std::string& feed, const FeedEntry& entry, std::string& archive, std::vector<std::uint8_t>& bytes, std::string& error) {
    archive = platform::join(feed, entry.file);
    if (!platform::read_file_bounded(archive, entry.size, bytes)) {
        error = "the feed's index names " + archive + (platform::exists(archive) ? " with another size than the file has" : ", which does not read");
        return false;
    }
    if (bytes.size() != entry.size || hash_hex(bytes) != entry.sha256) { error = "the feed's index names " + archive + " with another size or SHA-256 than the file has"; return false; }
    return true;
}

bool extract_package(const ZipTree& tree, std::string_view archive, const ExportManifest& m, std::string_view strip, const std::vector<std::string>& components, const std::string& partial,
                     const std::string& dest, std::string& error, const std::vector<std::string>& carried) {
    (void)platform::remove_directory(partial);
    const auto fail = [&](std::string why) { error = std::move(why); (void)platform::remove_directory(partial); return false; };
    if (!platform::create_directories(partial)) return fail("cannot write " + partial);
    for (const ExportFile& f : m.files) {
        if (!f.component.empty() && !components.empty() && std::find(components.begin(), components.end(), f.component) == components.end()) continue;
        std::vector<std::uint8_t> bytes;
        platform::FileInfo info;
        const bool kept = std::find(carried.begin(), carried.end(), f.component) != carried.end();
        const bool got = kept ? platform::read_file_bounded(platform::join(dest, f.path.substr(strip.size())), f.size, bytes) : tree.stat(f.path, info) && info.size == f.size && tree.read(f.path, bytes);
        if (!got || bytes.size() != f.size || hash_hex(bytes) != f.sha256) return fail(f.path + " of " + (kept ? dest : std::string(archive)) + " does not match its manifest");
        const std::string path = platform::join(partial, f.path.substr(strip.size()));
        if (!platform::create_directories(std::string(platform::parent_path(path))) || !platform::write_file(path, bytes)) return fail("cannot write " + path);
        if (f.executable && !platform::set_executable(path)) return fail("cannot mark " + path + " executable");
    }
    for (const std::string& name : {std::string(kArchiveNames.manifest), std::string(kArchiveNames.signature)}) {
        std::vector<std::uint8_t> bytes;
        if (!tree.read(name, bytes)) return fail("cannot read " + name + " of " + std::string(archive));
        if (!platform::write_file(platform::join(partial, name), bytes)) return fail("cannot write " + platform::join(partial, name));
    }
    // the installed folder moved aside in one rename, the new one in its place: a failure leaves the old one whole, never half deleted
    const std::string parent(platform::parent_path(dest)), name(platform::file_name(dest));
    sweep_leftovers(dest);
    const std::string old = platform::join(parent, "." + name + ".old-" + std::to_string(platform::current_process_id()));
    const bool had = platform::exists(dest) || platform::is_link(dest);
    (void)platform::remove_directory(old);
    std::string rename_err;
    if (had && !platform::rename(dest, old, &rename_err)) return fail("cannot replace the installed " + dest + ": " + (rename_err.empty() ? "rename failed" : rename_err));
    if (!platform::rename(partial, dest, &rename_err)) {
        if (had) (void)platform::rename(old, dest);
        return fail("cannot move " + partial + " to " + dest + (rename_err.empty() ? "" : ": " + rename_err));
    }
    if (had) (void)platform::remove_directory(old);
    return true;
}

}  // namespace detail

bool feed_file_name_valid(std::string_view name) { return detail::archive_file_name(name); }

bool parse_feed_index(std::string_view text, std::span<const std::string> signatures, std::string_view key_file, std::string_view home, FeedIndex& out, std::string& error, bool editor) {
    out = FeedIndex{};
    const std::string where(kExportIndex);
    if (text.size() > kMaxIndexBytes) { error = where + " is larger than an index can be: refused unread"; return false; }
    // the signature first: no byte of the index is parsed before it verifies
    ExportKey key;
    const std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
    const std::vector<std::string> sigs(signatures.begin(), signatures.end());
    if (editor) for (const auto& sig : sigs) {
        if (!detail::editor_signature(signature_line(sig), bytes, key)) continue;
        out.editor_key = key.public_key;
        break;
    }
    if (out.editor_key.empty() && !verifying_key(bytes, sigs, key_file, detail::package_home(home), "the feed's index", key, error)) {
        if (sigs.empty()) error = where + " carries no signature: an index of version 1 carries none and is not read; its publisher writes the feed again";
        return false;
    }
    Value v;
    if (!parse(text, v, where, error)) return false;
    const Value* access = v.find("class");
    if (access == nullptr || access->type() != Type::String) { error = where + " names no class"; return false; }
    if (access->as_string() != key.access) {
        error = "the feed's index of class " + access->as_string() + " does not verify with the key of class " + access->as_string() + ": it is signed with the key of class " + key.access;
        return false;
    }
    std::int64_t version = 0;
    if (!feed_entries(v, where, version, out.packages, error)) return false;
    if (version != kFeedVersion) { error = where + " is of version " + std::to_string(version) + ", a signed index is version " + std::to_string(kFeedVersion); return false; }
    out.access = access->as_string();
    if (!detail::size_member(v, "generation", where, out.generation, error)) return false;
    for (const FeedEntry& e : out.packages)
        if (!out.editor_key.empty() && e.kind != kKindEditor) { error = "an editor author's feed holds only editor packages"; return false; }
        else if (e.access != out.access) { error = "the feed's index of class " + out.access + " names " + e.file + " of class " + e.access; return false; }
    return true;
}

bool read_feed_index(std::string_view folder, std::string_view key_file, std::string_view home, FeedIndex& out, std::string& error, bool editor) {
    const std::string dir = platform::normalize_as_used(folder);
    std::string text;
    std::vector<std::string> sigs;
    if (!detail::read_index_files(dir, text, sigs, error)) { error = std::string(folder) + " is no folder feed: " + error; return false; }
    if (!parse_feed_index(text, sigs, key_file, home, out, error, editor)) { error = dir + ": " + error; return false; }
    return true;
}

std::string feed_signature_class(std::string_view folder, std::string_view signature_file) {
    std::vector<std::uint8_t> b;
    if (!platform::read_file_bounded(platform::join(platform::normalize_as_used(folder), std::string(signature_file)), kMaxSignatureBytes, b)) return {};
    const SignatureLine line = signature_line(std::string_view(reinterpret_cast<const char*>(b.data()), b.size()));
    std::string ignored;
    return valid_access_class(line.access, ignored) ? line.access : std::string();
}

bool read_feed(std::string_view folder, std::vector<FeedEntry>& out, std::string& error) {
    FeedIndex index;
    if (!read_feed_index(folder, {}, {}, index, error)) return false;
    out = std::move(index.packages);
    return true;
}

std::string feed_location(std::string_view from) {
    if (from.starts_with("https://") || from.starts_with("http://")) {
        while (from.size() > 1 && from.back() == '/') from.remove_suffix(1);
        return std::string(from);
    }
    const std::string canonical = platform::canonical_path(from);
    return canonical.empty() ? platform::normalize_as_used(from) : platform::normalize_as_used(canonical);
}

bool check_feed_generation(std::string_view home, std::string_view location, const FeedIndex& index, bool remember, std::string& error) {
    return detail::check_generation(home, seen_path(home), kSeenFormat, location, index.access, index.generation, remember, error);
}

namespace detail {
bool check_generation(std::string_view home, const std::string& file, std::string_view format, std::string_view location, const std::string& access, std::uint64_t generation,
                      bool remember, std::string& error) {
    // the starter's memory against an older index, which a call's reads keep too
    const platform::EngineRootAccess own_memory(platform::EngineRoot::FeedMemory, detail::package_home(home) == export_home() ? export_home() : std::string());
    // one reader and writer of the memory at a time: two installs never lose a generation between them
    platform::FileLock lock;
    if (remember) {
        if (!detail::private_home(home, error)) return false;
        bool held = false;
        for (int i = 0; i < 50 && !(held = lock.acquire(file + ".lock")); ++i) platform::sleep_ns(100000000);
        if (!held) { error = "another install holds " + file + ".lock"; return false; }
    }
    Value v(Object{{"format", Value(format)}, {"version", Value(std::int64_t{1})}, {"seen", Value(Array{})}});
    if (platform::exists(file)) {
        Value read;
        if (!detail::read_json_file(file, read, error)) return false;
        const Value* seen = read.find("seen");
        if (seen == nullptr || seen->type() != Type::Array) { error = file + " is no list of seen feeds"; return false; }
        v = std::move(read);
    }
    Array& seen = v.find("seen")->as_array();
    // a folder feed holds one class: an index of another class at a remembered folder is refused, so a location cannot change its class unnoticed
    const bool folder = !location.starts_with("https://") && !location.starts_with("http://");
    for (const Value& s : seen) {
        const Value* l = s.find("location");
        const Value* c = s.find("class");
        if (!folder || l == nullptr || c == nullptr || l->type() != Type::String || c->type() != Type::String || l->as_string() != location || c->as_string() == access) continue;
        error = "the feed " + std::string(location) + " offers its " + (format == kSeenFormat ? "index" : "package index") + " of class " + access + ", and this user has read it as the feed of class " +
                c->as_string() + ": a folder feed holds one class; jage export feeds forget " + std::string(location) + " accepts the change";
        return false;
    }
    for (Value& s : seen) {
        const Value* l = s.find("location");
        const Value* c = s.find("class");
        Value* g = s.find("generation");
        if (l == nullptr || c == nullptr || g == nullptr || l->as_string() != location || c->as_string() != access) continue;
        const std::uint64_t had = static_cast<std::uint64_t>(std::max<std::int64_t>(0, g->as_int()));
        if (generation < had) {
            error = "the feed " + std::string(location) + " offers its " + (format == kSeenFormat ? "index" : "package index") + " of class " + access + " at generation " +
                    std::to_string(generation) + ", and this user has read generation " + std::to_string(had) +
                    " of it: an older index is refused (a downgrade); jage export feeds forget " + std::string(location) + " accepts a feed rebuilt from its start";
            return false;
        }
        if (generation == had || !remember) return true;
        *g = Value(generation);
        if (!platform::create_directories(std::string(platform::parent_path(file))) || !platform::write_text(file, core::json::write(v))) { error = "cannot write " + file; return false; }
        return true;
    }
    if (!remember) return true;
    seen.emplace_back(Object{{"location", Value(std::string(location))}, {"class", Value(access)}, {"generation", Value(generation)}});
    if (!platform::create_directories(std::string(platform::parent_path(file))) || !platform::write_text(file, core::json::write(v))) { error = "cannot write " + file; return false; }
    return true;
}
}  // namespace detail

bool forget_feed_generations(std::string_view home, std::string_view location, std::string& error, std::size_t* forgotten) {
    if (forgotten != nullptr) *forgotten = 0;
    const std::string key = feed_location(location);
    // the export and package indexes and the launcher's listing share the feed location
    const std::string folder = detail::package_home(home);
    for (const std::string& file : {seen_path(home), platform::join(folder, std::string(kPackageFeedsSeen)), platform::join(folder, "hub-feeds-seen.json")}) {
        if (!platform::exists(file)) continue;
        Value v;
        if (!detail::read_json_file(file, v, error)) return false;
        Value* seen = v.find("seen");
        if (seen == nullptr || seen->type() != Type::Array) { error = file + " is no list of seen feeds"; return false; }
        const std::size_t gone = std::erase_if(seen->as_array(), [&](const Value& s) { const Value* l = s.find("location"); return l != nullptr && l->type() == Type::String && l->as_string() == key; });
        if (forgotten != nullptr) *forgotten += gone;
        if (gone != 0 && !platform::write_text(file, core::json::write(v))) { error = "cannot write " + file; return false; }
    }
    return true;
}

const FeedEntry* choose_export(const std::vector<FeedEntry>& entries, std::string_view platform_name) {
    return choose_export_for(entries, platform_name, core::version_name(), engine_commit_name());
}

const FeedEntry* choose_export_for(const std::vector<FeedEntry>& entries, std::string_view platform_name, std::string_view version, std::string_view commit) {
    const FeedEntry* pick = nullptr;
    const auto rank = [](const FeedEntry& e) { return e.compatible_from.empty() ? 1 : 0; };
    for (const FeedEntry& e : entries) {
        if (e.kind != kKindExport || e.platform != platform_name) continue;
        const bool fits = e.compatible_from.empty() ? e.engine_commit == commit && !engine_commit_unknown(e.engine_commit) : engine_version_in_range(version, e.compatible_from, e.compatible_below) && engine_modules_part(e.engine_commit) == engine_modules_part(commit);
        if (fits && (pick == nullptr || rank(e) > rank(*pick) || (rank(e) == rank(*pick) && e.sequence > pick->sequence))) pick = &e;
    }
    return pick;
}

bool feed_engine_entry(const FeedEntry& e, std::string_view system) {
    const std::string listed = feed_system(system, e.engine_commit);
    return e.kind == kKindEngine && ((e.part.empty() && e.platform == listed) || (e.part == kEngineCore && e.platform == listed + "-" + std::string(kEngineCore)));
}

const FeedEntry* choose_engine(const std::vector<FeedEntry>& entries, std::string_view commit, std::string& error, bool full, std::string_view version) {
    const std::string system(core::build_platform());
    std::vector<std::string> own, commits, with_modules;
    for (const core::ModuleIdentity& m : core::modules()) own.emplace_back(m.name);
    // one release whatever build metadata either text carries, as the pin reads it
    const auto of_version = [&](const FeedEntry& e) { bool valid = false; return version.empty() || e.engine_version == version || (compare_engine_versions(e.engine_version, version, valid) == 0 && valid); };
    const FeedEntry* pick = nullptr;
    const auto is_core = [](const FeedEntry& e) { return e.part == kEngineCore; };
    const auto add = [](std::vector<std::string>& to, const std::string& c) { if (std::find(to.begin(), to.end(), c) == to.end()) to.push_back(c); };
    for (const FeedEntry& e : entries) {
        if (!feed_engine_entry(e, system) || (full && is_core(e)) || !of_version(e)) continue;
        if (commit.empty() ? e.modules != own || engine_modules_part(e.engine_commit).empty() != own.empty() : !commit_pin_names(e.engine_commit, commit)) {
            if (!commit.empty() && e.engine_commit.starts_with(commit)) add(with_modules, e.engine_commit);
            continue;
        }
        add(commits, e.engine_commit);
        // the newest engine; of one engine its core before its full package
        const bool same = pick != nullptr && pick->engine_commit == e.engine_commit;
        if (pick == nullptr || (same ? is_core(e) && !is_core(*pick) : e.sequence > pick->sequence) || (same && is_core(e) == is_core(*pick) && e.sequence > pick->sequence)) pick = &e;
    }
    if (pick == nullptr) {
        error = "no " + std::string(full ? "full " : "") + "engine package for " + system + (commit.empty() ? std::string() : " of commit " + std::string(commit)) + (version.empty() ? std::string() : " of version " + std::string(version)) +
                (with_modules.empty() ? std::string() : " without engine modules; with them it has " + with_modules.front() + ", which its whole name installs");
        return nullptr;
    }
    if (!version.empty() && commit.empty() && commits.size() > 1) { error = "the version " + std::string(version) + " names " + std::to_string(commits.size()) + " engines: " + commits[0] + " and " + commits[1] + ", name one by --commit"; return nullptr; }
    // a shortened commit an engine with modules begins with as well
    if (commits.size() == 1 && commit.size() < commits[0].size()) commits.insert(commits.end(), with_modules.begin(), with_modules.end());
    if (!commit.empty() && commits.size() > 1) { error = "the commit " + std::string(commit) + " names " + std::to_string(commits.size()) + " engines: " + commits[0] + " and " + commits[1]; return nullptr; }
    return pick;
}

namespace {
// an archive of a call checked and copied into the feed's folder, not named by the index yet
struct StagedArchive {
    ExportManifest manifest;  // its files left out
    SigningKey key;
    std::string file, part, sha256;
    std::uint64_t size = 0;
};

bool copy_into_feed(const std::string& archive, const std::string& dest, const std::vector<std::uint8_t>& bytes, std::string& error) {
    std::vector<std::uint8_t> there;
    if (platform::normalize_as_used(archive) == dest || (platform::read_file_bounded(dest, bytes.size(), there) && there == bytes) || platform::write_file(dest, bytes)) return true;
    error = "cannot write " + dest;
    return false;
}

// an archive with a signed manifest: an export package, a full engine or an engine's core
bool stage_package(const std::string& folder, const std::string& archive, std::vector<std::uint8_t> bytes, std::string_view key_file, StagedArchive& out, std::string& error) {
    std::shared_ptr<ZipTree> tree;
    std::string signing;
    std::vector<std::string> mismatches;
    ExportManifest& m = out.manifest;
    if (!detail::open_package_bytes(bytes, archive, key_file, export_home(), tree, m, signing, mismatches, error)) { error = archive + ": " + error; return false; }
    if (!mismatches.empty()) { error = archive + " does not match its signed manifest: " + detail::summary(mismatches); return false; }
    // the index is signed with the class's key, the one that verifies the package; the feed holds that class only
    ExportKey verifies;
    std::string index_signing;
    if (!detail::package_signing_key(m.access, {}, out.key, index_signing, error) || !class_key(m.access, key_file, export_home(), verifies, error)) { error = archive + ": " + error; return false; }
    if (out.key.public_hex() != verifies.public_key) { error = "JAGE_EXPORT_SIGNING_KEY is not the key of class " + m.access + " that verifies " + archive + ": the feed's index is signed with its class's key"; return false; }
    if (!detail::check_feed_class(folder, m.access, out.key, error)) { error = archive + ": " + error; return false; }
    if (!m.parts.empty() && detail::archive_components(m, *tree).size() < m.components.size()) out.part = std::string(kEngineCore);
    out.file = detail::feed_file_name(m, out.part);
    out.size = bytes.size();
    out.sha256 = detail::hash_hex(bytes);
    m.files.clear();
    return copy_into_feed(archive, platform::join(folder, out.file), bytes, error);
}
}  // namespace

bool add_to_feed(std::string_view feed, std::span<const std::string> archives, std::string_view key_file, std::uint32_t keep, std::vector<FeedEntry>& added, std::string& error,
                 std::span<const std::string> keep_commits, FeedPruned* pruned) {
    FeedPruned ignored;
    FeedPruned& left = pruned != nullptr ? *pruned : ignored;
    left = FeedPruned{};
    added.clear();
    const std::string folder = platform::normalize_as_used(feed);
    if (!platform::create_directories(folder)) { error = "cannot write " + folder; return false; }
    std::vector<StagedArchive> packages, parts;
    std::vector<std::string> unsigned_archives;
    for (const std::string& archive : archives) {
        // read once: the bytes verified are the bytes the feed gets and its index names
        std::vector<std::uint8_t> bytes;
        if (!read_archive(archive, bytes, error)) return false;
        ZipTree tree;
        platform::FileInfo info;
        if (tree.open_bytes(bytes, "", error) && !tree.stat(kArchiveNames.manifest, info)) { unsigned_archives.push_back(archive); continue; }
        StagedArchive s;
        if (!stage_package(folder, archive, std::move(bytes), key_file, s, error)) return false;
        packages.push_back(std::move(s));
    }
    // a part carries no signature of its own: the signed manifest of an engine added with it names its SHA-256
    for (const std::string& archive : unsigned_archives) {
        std::vector<std::uint8_t> bytes;
        if (!read_archive(archive, bytes, error)) return false;
        const std::string sha256 = detail::hash_hex(bytes);
        // two systems' parts with the same bytes are one archive under two names: each name a manifest gives it gets its file
        std::set<std::string_view> names;
        for (const StagedArchive& s : packages)
            for (const EngineArchivePart& p : s.manifest.parts)
                if (p.sha256 == sha256 && p.size == bytes.size() && names.insert(p.file).second && !copy_into_feed(archive, platform::join(folder, p.file), bytes, error)) return false;
        if (names.empty()) { error = archive + " holds no signed manifest, and no engine package added with it names it as its part: add it together with its engine's core or full package"; return false; }
    }
    for (const StagedArchive& s : packages) {
        if (s.part.empty()) continue;
        for (const EngineArchivePart& p : s.manifest.parts) {
            if (!std::binary_search(s.manifest.components.begin(), s.manifest.components.end(), p.name)) continue;
            FeedEntry e;
            e.file = p.file;
            e.size = p.size;
            e.sha256 = p.sha256;
            std::string path;
            std::vector<std::uint8_t> bytes;
            if (!platform::exists(platform::join(folder, p.file))) { error = s.file + " names its part " + p.name + " in " + p.file + ", which neither this call nor the feed holds"; return false; }
            if (!detail::feed_archive(folder, e, path, bytes, error)) return false;
            parts.push_back(StagedArchive{s.manifest, s.key, p.file, p.name, p.sha256, p.size});
        }
    }
    // the parts before the core that names them, the core before the full package
    std::stable_partition(packages.begin(), packages.end(), [](const StagedArchive& s) { return !s.part.empty(); });
    for (const std::vector<StagedArchive>* list : {&parts, &packages})
        for (const StagedArchive& s : *list) {
            FeedEntry e;
            if (!detail::feed_put(folder, s.file, s.manifest, s.part, s.size, s.sha256, keep, keep_commits, s.key, e, left, error)) return false;
            added.push_back(std::move(e));
        }
    return true;
}

}  // namespace jage::build
