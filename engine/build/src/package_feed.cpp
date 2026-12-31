// A folder feed's project package index: packages.json beside index.json, its generations, publish (manual 45, "Feeds").
#include "jage/build/package_feed.hpp"

#include <algorithm>
#include <set>

#include "json_members.hpp"
#include "package_internal.hpp"
#include "jage/assets/http.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"

namespace jage::build {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::int64_t kPackageFeedVersion = 1;
constexpr std::string_view kSeenFormat = "jage-package-feeds-seen";

std::string text_of(const Value& v, std::string_view key) {
    const Value* x = v.find(key);
    return x != nullptr && x->type() == Type::String ? x->as_string() : std::string();
}
Value strings_json(const std::vector<std::string>& items) {
    Array a;
    for (const std::string& s : items) a.emplace_back(s);
    return Value(std::move(a));
}
std::string next_signature() { return std::string(kPackageIndexSignature) + ".next"; }
// a yank's reason: 1 to 200 characters of well-formed UTF-8 without a C0 or C1 control character
bool reason_valid(std::string_view r) {
    if (!core::valid_utf8(r)) return false;
    std::size_t characters = 0;
    for (std::size_t i = 0; i < r.size(); ++i) {
        const auto c = static_cast<unsigned char>(r[i]);
        if (c < 0x20 || c == 0x7f || (c == 0xC2 && i + 1 < r.size() && static_cast<unsigned char>(r[i + 1]) < 0xA0)) return false;
        if ((c & 0xC0) != 0x80) ++characters;
    }
    return characters >= 1 && characters <= 200;
}

// The index verified, parsed and checked; `key` is the key whose signature it carries.
bool parse_feed(std::string_view text, std::span<const std::string> signatures, std::span<const std::string> key_files, std::string_view home, PackageFeedIndex& out,
                ExportKey& key, std::string& error) {
    out = PackageFeedIndex{};
    const std::string where(kPackageIndex);
    if (signatures.empty()) { error = where + " carries no signature"; return false; }
    if (!detail::verify_index_signature(kKindPackage, text, signatures, key_files, detail::package_home(home), "the feed's package index", key, error)) return false;
    Value v;
    core::json::ParseError pe;
    if (!core::json::parse(text, v, pe) || v.type() != Type::Object) { error = where + " is no JSON object"; return false; }
    if (!detail::package_members_known(v, {"format", "version", "class", "generation", "packages"}, where, error)) return false;
    std::int64_t version = 0;
    const Value* list = nullptr;
    if (text_of(v, "format") != kArchiveNames.package_feed || !detail::int_member(v, "version", where, version, error) || version != kPackageFeedVersion) {
        if (error.empty()) error = where + " is no " + std::string(kArchiveNames.package_feed) + " of version " + std::to_string(kPackageFeedVersion);
        return false;
    }
    out.access = text_of(v, "class");
    if (out.access != key.access) { error = where + " of class " + out.access + " is signed with the key of class " + key.access; return false; }
    if (!detail::size_member(v, "generation", where, out.generation, error) || !detail::array_member(v, "packages", where, list, error)) return false;
    for (std::size_t i = 0; i < list->as_array().size(); ++i) {
        const Value& p = list->as_array()[i];
        const std::string at = where + " packages " + std::to_string(i);
        PackageFeedEntry e;
        if (!detail::object_at(p, at, error) ||
            !detail::package_members_known(p, {"file", "name", "version", "class", "prefix", "engine", "platforms", "dependencies", "parts", "display_name", "description", "licence",
                                               "yanked", "sequence", "size", "sha256", "tree"},
                                           at, error) ||
            !detail::string_member(p, "file", at, e.file, error) || !detail::string_member(p, "name", at, e.name, error) || !detail::string_member(p, "version", at, e.version, error) ||
            !detail::string_member(p, "class", at, e.access, error) || !detail::string_member(p, "prefix", at, e.prefix, error) ||
            !detail::string_member(p, "display_name", at, e.display_name, error) || !detail::string_member(p, "description", at, e.description, error) || !detail::string_member(p, "licence", at, e.licence, error) ||
            !detail::string_member(p, "yanked", at, e.yanked, error) || !detail::size_member(p, "sequence", at, e.sequence, error) ||
            !detail::size_member(p, "size", at, e.size, error) || !detail::string_member(p, "sha256", at, e.sha256, error) || !detail::string_member(p, "tree", at, e.tree, error))
            return false;
        const auto bad = [&](std::string_view member) { error = at + " has no valid " + std::string(member); return false; };
        std::string normalized;
        if (!assets::plain_package_text(e.name)) return bad("name");
        if (!assets::parse_package_version(e.version, normalized) || normalized != e.version) return bad("version");
        if (e.file != package_feed_file_name(e.name, e.version) || !package_feed_file_name_valid(e.file)) return bad("file");
        if (e.access != out.access) { error = at + " is of class " + e.access + " in the package index of class " + out.access; return false; }
        if (!assets::plain_package_text(e.prefix)) return bad("prefix");
        const Value* engine = p.find("engine");
        if (engine == nullptr || engine->type() != Type::Object || !detail::package_members_known(*engine, {"compatible", "abi_layouts"}, at + " engine", error)) return error.empty() ? bad("engine") : false;
        if (!detail::read_package_range(engine->find("compatible"), e.compatible)) return bad("engine.compatible");
        if (!detail::read_package_strings(engine->find("abi_layouts"), e.abi_layouts, true) || !std::ranges::all_of(e.abi_layouts, [](const std::string& l) { return assets::lower_hex(l, 16); }))
            return bad("engine.abi_layouts");
        if (!detail::read_package_strings(p.find("platforms"), e.platforms, true)) return bad("platforms");
        if (!detail::read_package_requirements(p.find("dependencies"), e.dependencies)) return bad("dependencies");
        if (!detail::read_package_parts(p.find("parts"), e.parts)) return bad("parts");
        if (!assets::lower_hex(e.sha256, 64) || !assets::lower_hex(e.tree, 64)) return bad("sha256 or tree");
        if (!out.packages.empty() && !(out.packages.back().file < e.file)) { error = at + " is out of order or listed twice"; return false; }
        out.packages.push_back(std::move(e));
    }
    return true;
}

bool not_a_link(const std::string& path, std::string& error) {
    if (!platform::is_link(path)) return true;
    error = path + " is a link: a feed's index files and archives are files of the feed's own folder";
    return false;
}

// The index signed with `key`: the new signature beside the old one, the index, then the signature in place, so a reader or a writer after a crash
// finds a pair that verifies.
bool write_signed_index(const std::string& folder, const PackageFeedIndex& index, const SigningKey& key, std::string& error) {
    const std::string index_file = platform::join(folder, std::string(kPackageIndex)), signature = platform::join(folder, std::string(kPackageIndexSignature)),
                      next = platform::join(folder, next_signature());
    const std::string text = write_package_feed(index);
    const std::string sig = detail::signature_text(key, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()), index.access);
    if (!platform::write_text(next, sig)) { error = "cannot write " + next; return false; }
    if (!platform::write_text(index_file, text)) { (void)platform::remove_file(next); error = "cannot write " + index_file; return false; }
    const std::string temp = platform::temp_sibling(signature);
    if (!platform::write_text(temp, sig) || !platform::replace_file(temp, signature)) { error = "cannot replace " + signature + ": the feed reads with " + next + " until the next write"; return false; }
    (void)platform::remove_file(next);
    return true;
}

PackageFeedEntry entry_of(const OpenedPackage& p, const std::string& file, std::uint64_t size, std::uint64_t sequence) {
    PackageFeedEntry e;
    const PackageManifest& m = p.manifest;
    e.file = file;
    e.name = m.name;
    e.version = m.version;
    e.access = m.access;
    e.prefix = m.prefix;
    if (const Value* d = p.descriptor.find("display_name"); d != nullptr && d->type() == Type::String) e.display_name = d->as_string();
    if (const Value* d = p.descriptor.find("description"); d != nullptr && d->type() == Type::String) e.description = d->as_string();
    e.licence = m.licence;
    e.sha256 = p.sha256;
    e.tree = p.tree;
    e.compatible = m.compatible;
    e.abi_layouts = m.abi_layouts;
    e.platforms = m.platforms;
    e.dependencies = m.dependencies;
    e.parts = m.parts;
    e.sequence = sequence;
    e.size = size;
    return e;
}

}  // namespace

std::string package_feed_file_name(std::string_view name, std::string_view version) {
    return std::string(name) + "-" + std::string(version) + std::string(kArchiveNames.package_ending);
}

bool package_feed_file_name_valid(std::string_view name) {
    const bool chars = std::ranges::all_of(name, [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '+' || c == '-' || c == '_'; });
    return chars && name.size() <= 200 && name.size() > kArchiveNames.package_ending.size() && package_archive_name(name) && !name.starts_with(".") && name.find("..") == std::string_view::npos;
}

std::string write_package_feed(const PackageFeedIndex& index) {
    Array packages;
    for (const PackageFeedEntry& e : index.packages) {
        Array layouts;
        for (const std::string& l : e.abi_layouts) layouts.emplace_back(l);
        packages.emplace_back(Object{{"file", Value(e.file)}, {"name", Value(e.name)}, {"version", Value(e.version)}, {"class", Value(e.access)}, {"prefix", Value(e.prefix)},
                                     {"engine", Value(Object{{"compatible", Value(Object{{"from", Value(e.compatible.from)}, {"below", Value(e.compatible.below)}})},
                                                             {"abi_layouts", Value(std::move(layouts))}})},
                                     {"platforms", strings_json(e.platforms)}, {"dependencies", detail::package_requirements_json(e.dependencies)},
                                     {"parts", package_parts_json(e.parts)}, {"display_name", Value(e.display_name)}, {"description", Value(e.description)}, {"licence", Value(e.licence)}, {"yanked", Value(e.yanked)},
                                     {"sequence", Value(e.sequence)}, {"size", Value(e.size)}, {"sha256", Value(e.sha256)}, {"tree", Value(e.tree)}});
    }
    return core::json::write(Value(Object{{"format", Value(kArchiveNames.package_feed)}, {"version", Value(kPackageFeedVersion)}, {"class", Value(index.access)},
                                          {"generation", Value(index.generation)}, {"packages", Value(std::move(packages))}}));
}

bool parse_package_feed(std::string_view text, std::span<const std::string> signatures, std::span<const std::string> key_files, std::string_view home, PackageFeedIndex& out,
                        std::string& error) {
    ExportKey key;
    return parse_feed(text, signatures, key_files, home, out, key, error);
}

bool read_package_feed(std::string_view folder, std::span<const std::string> key_files, std::string_view home, PackageFeedIndex& out, bool& present, std::string& error) {
    out = PackageFeedIndex{};
    const std::string dir = platform::normalize_as_used(folder);
    const std::string index = platform::join(dir, std::string(kPackageIndex));
    present = platform::exists(index) || platform::is_link(index);
    if (!present) return true;
    for (const std::string& f : {index, platform::join(dir, std::string(kPackageIndexSignature)), platform::join(dir, next_signature())})
        if (!not_a_link(f, error)) return false;
    std::string text;
    std::vector<std::string> sigs;
    if (!detail::read_index_files(dir, text, sigs, error, kPackageIndex, kPackageIndexSignature)) return false;
    if (!parse_package_feed(text, sigs, key_files, home, out, error)) { error = dir + ": " + error; return false; }
    return true;
}

bool check_package_feed_generation(std::string_view home, std::string_view location, const PackageFeedIndex& index, bool remember, std::string& error) {
    return detail::check_generation(home, platform::join(detail::package_home(home), std::string(kPackageFeedsSeen)), kSeenFormat, location, index.access, index.generation, remember,
                                    error);
}

bool package_feed_archive(std::string_view feed, const PackageFeedEntry& entry, std::string& archive, std::vector<std::uint8_t>& bytes, std::string& error) {
    if (!package_feed_file_name_valid(entry.file)) { error = "the feed's package index names the file " + entry.file + ", which is not in the feed's folder"; return false; }
    archive = platform::join(platform::normalize_as_used(feed), entry.file);
    if (!not_a_link(archive, error)) return false;
    if (!platform::read_file_bounded(archive, entry.size, bytes)) {
        error = "the feed's package index names " + archive + (platform::exists(archive) ? " with another size than the file has" : ", which does not read");
        return false;
    }
    if (bytes.size() != entry.size || detail::hash_hex(bytes) != entry.sha256) { error = "the feed's package index names " + archive + " with another size or SHA-256 than the file has"; return false; }
    return true;
}

void fetch_package_index(const FeedSource& source, std::int64_t deadline_ns, PackageIndexFetch& out) {
    out = PackageIndexFetch{};
    // the index is small: without the run's deadline it gets the bound of any small answer
    const std::int64_t until = deadline_ns != 0 ? deadline_ns : assets::http::small_answer_deadline(60000);
    out.ok = detail::service_get(source, "/v1/package-index", std::uint64_t{16} << 20, out.body, out.status, out.error, &out.unreachable, until);
}

bool read_package_feed_view(std::string_view home, const FeedSource& source, std::span<const std::string> key_files, PackageFeedView& out, std::string& error, bool remember,
                            bool* unreachable, std::int64_t deadline_ns) {
    PackageIndexFetch fetched;
    fetch_package_index(source, deadline_ns, fetched);
    return package_feed_view_of(home, source, key_files, std::move(fetched), out, error, remember, unreachable);
}

bool package_feed_view_of(std::string_view home, const FeedSource& source, std::span<const std::string> key_files, PackageIndexFetch fetched, PackageFeedView& out,
                          std::string& error, bool remember, bool* unreachable) {
    out = PackageFeedView{};
    out.location = source.location;
    if (unreachable != nullptr) *unreachable = fetched.unreachable;
    std::vector<std::uint8_t> body = std::move(fetched.body);
    const int status = fetched.status;
    error = std::move(fetched.error);
    const std::string where = source.location + "/v1/package-index";
    if (!fetched.ok) {
        if (status != 404) return false;
        // a service before the route serves export and engine packages only; one that served project packages to this user is not taken at its word
        error.clear();
        const std::string memory = platform::join(detail::package_home(home), std::string(kPackageFeedsSeen));
        if (platform::exists(memory)) {
            Value seen;
            if (!detail::read_json_file(memory, seen, error)) return false;
            if (const Value* rows = seen.find("seen"); rows != nullptr && rows->type() == Type::Array)
                for (const Value& row : rows->as_array()) {
                    if (text_of(row, "location") != source.location) continue;
                    const Value* g = row.find("generation");
                    error = "the feed service " + source.location + " served project packages of class " + text_of(row, "class") + " at generation " +
                            std::to_string(g != nullptr && g->type() == Type::Int ? g->as_int() : 0) +
                            " to this user and now answers that it serves none: refused; jage export feeds forget " + source.location + " accepts the change";
                    return false;
                }
        }
        out.serves_packages = false;
        return true;
    }
    Value v;
    core::json::ParseError perr;
    std::string format;
    const Value* feeds = nullptr;
    if (!core::json::parse(std::string_view(reinterpret_cast<const char*>(body.data()), body.size()), v, perr)) { error = where + " is no JSON: " + perr.message; return false; }
    if (!detail::object_at(v, where, error) || !detail::string_member(v, "format", where, format, error) || !detail::array_member(v, "feeds", where, feeds, error)) return false;
    if (format != kPackageViewFormat) { error = where + " is no " + std::string(kPackageViewFormat); return false; }
    const Value* version = v.find("version");
    if (version == nullptr || version->type() != Type::Int || version->as_int() != 1) {
        error = where + " is a " + std::string(kPackageViewFormat) + " of another version than 1, the one this engine reads: update the engine";
        return false;
    }
    out.account = text_of(v, "account");
    std::set<std::string> seen;
    for (const Value& f : feeds->as_array()) {
        std::string access, text, sig;
        if (!detail::object_at(f, where, error) || !detail::string_member(f, "class", where, access, error) || !detail::string_member(f, "index", where, text, error) ||
            !detail::string_member(f, "signature", where, sig, error))
            return false;
        if (!valid_access_class(access, error)) return false;
        if (!seen.insert(access).second) { error = where + " names the class " + access + " twice"; return false; }
        std::vector<std::string> sigs{sig};
        if (const Value* next = f.find("next_signature"); next != nullptr && next->type() == Type::String) sigs.push_back(next->as_string());
        if (detail::vendor_class(access) && detail::key_for(key_files, access).empty() && !export_key_held(home, access)) { out.needs_key.push_back(access); continue; }
        PackageFeedIndex index;
        if (!parse_package_feed(text, sigs, key_files, home, index, error)) { error = where + ", class " + access + ": " + error; return false; }
        if (index.access != access) { error = where + " serves the package index of class " + index.access + " as the class " + access; return false; }
        if (!check_package_feed_generation(home, source.location, index, remember, error)) return false;
        out.classes.push_back(std::move(index));
    }
    std::ranges::sort(out.classes, {}, &PackageFeedIndex::access);
    if (const Value* names = v.find("licensed_packages"); names != nullptr && names->type() == Type::Array)
        for (const Value& n : names->as_array())
            if (n.type() == Type::String && assets::plain_package_text(n.as_string())) out.licensed_packages.push_back(n.as_string());
    return true;
}

bool package_service_archive(const FeedSource& source, const PackageFeedEntry& entry, std::string& archive, std::vector<std::uint8_t>& bytes, std::string& error,
                             ProgressSink* progress) {
    if (!package_feed_file_name_valid(entry.file)) { error = "the feed's package index names the file " + entry.file + ", which is no archive of a feed"; return false; }
    FeedEntry e;
    e.file = entry.file;
    e.access = entry.access;
    e.size = entry.size;
    e.sha256 = entry.sha256;
    if (!detail::fetch_archive_bytes(source, e, bytes, error, progress)) return false;
    archive = source.location + "/v1/packages/" + entry.access + "/" + entry.file;
    return true;
}

bool publish_packages(std::string_view feed, std::span<const std::string> archives, std::string_view key_file, std::string_view home, PublishResult& out, std::string& error) {
    out = PublishResult{};
    const std::string folder = platform::normalize_as_used(feed);
    out.feed = folder;
    struct Ready {
        std::string source, file;
        std::vector<std::uint8_t> bytes;
        OpenedPackage package;
    };
    // every archive verified before anything is written
    std::vector<Ready> ready;
    std::string access;
    for (const std::string& archive : archives) {
        Ready r;
        r.source = platform::normalize_as_used(archive);
        if (!detail::read_archive_bytes(r.source, r.bytes, error)) return false;
        std::vector<std::string> mismatches;
        if (!open_package_archive_bytes(r.bytes, r.source, key_file, home, r.package, mismatches, error)) { error = r.source + ": " + error; return false; }
        if (!mismatches.empty() || !r.package.matches) { error = r.source + " does not match its signed manifest: " + detail::summary(mismatches); return false; }
        const PackageManifest& m = r.package.manifest;
        if (!access.empty() && access != m.access) { error = "the archives are of the classes " + access + " and " + m.access + ": a feed holds one class"; return false; }
        access = m.access;
        r.file = package_feed_file_name(m.name, m.version);
        for (const Ready& other : ready)
            if (other.package.manifest.name == m.name && other.package.manifest.version == m.version && other.package.sha256 != r.package.sha256) { error = other.source + " and " + r.source + " are two archives of " + m.name + " " + m.version; return false; }
        ready.push_back(std::move(r));
    }
    if (ready.empty()) { error = "publish needs at least one archive"; return false; }
    SigningKey key;
    std::string index_signing;
    if (!detail::package_signing_key(access, {}, key, index_signing, error, kKindPackage)) return false;
    if (key.public_hex() != ready.front().package.key.public_key) {
        error = "JAGE_PACKAGE_SIGNING_KEY is not the key of class " + access + " that verifies " + ready.front().source + ": the feed's package index is signed with its class's key";
        return false;
    }
    if (const std::string named = feed_signature_class(folder); !named.empty() && named != access) {
        error = "the feed " + folder + " is the feed of class " + named + ": a package of " + access + " goes into a feed of its own class";
        return false;
    }
    if (!platform::create_directories(folder)) { error = "cannot write " + folder; return false; }
    platform::FileLock lock;
    if (!detail::lock_feed(folder, lock, error)) return false;
    const std::string index_file = platform::join(folder, std::string(kPackageIndex)), signature = platform::join(folder, std::string(kPackageIndexSignature)),
                      next = platform::join(folder, next_signature());
    for (const std::string& f : {index_file, signature, next})
        if (!not_a_link(f, error)) return false;
    PackageFeedIndex index;
    index.access = access;
    if (platform::exists(index_file)) {
        std::string text;
        std::vector<std::string> sigs;
        ExportKey verified;
        const std::vector<std::string> key_files = key_file.empty() ? std::vector<std::string>{} : std::vector<std::string>{std::string(key_file)};
        if (!detail::read_index_files(folder, text, sigs, error, kPackageIndex, kPackageIndexSignature) || !parse_feed(text, sigs, key_files, home, index, verified, error)) {
            error = "the package index of the feed " + folder + " does not read: " + error;
            return false;
        }
        if (index.access != access) { error = "the feed " + folder + " is the feed of class " + index.access + ": a package of " + access + " goes into a feed of its own class"; return false; }
        if (verified.public_key != key.public_hex()) { error = "the package index of the feed " + folder + " is signed with another key than the one that signs these packages"; return false; }
    }
    std::uint64_t sequence = 0;
    for (const PackageFeedEntry& e : index.packages) sequence = std::max(sequence, e.sequence);
    bool changed = false;
    for (Ready& r : ready) {
        const std::string dest = platform::join(folder, r.file);
        if (!not_a_link(dest, error)) return false;
        const auto held = std::ranges::find_if(index.packages, [&](const PackageFeedEntry& e) { return e.name == r.package.manifest.name && e.version == r.package.manifest.version; });
        if (held != index.packages.end() && held->sha256 != r.package.sha256) {
            error = "the feed " + folder + " holds " + held->name + " " + held->version + " with other bytes (SHA-256 " + held->sha256.substr(0, 12) +
                    "...): a published version never changes, so publish these files under a new version";
            return false;
        }
        // a held version whose file in the feed is gone or damaged gets the signed bytes back
        std::vector<std::uint8_t> there;
        const bool intact = r.source == dest || (platform::read_file_bounded(dest, r.bytes.size(), there) && there == r.bytes);
        if (!intact && !platform::write_file(dest, r.bytes)) { error = "cannot write " + dest; return false; }
        if (held == index.packages.end()) {
            index.packages.push_back(entry_of(r.package, r.file, r.bytes.size(), ++sequence));
            changed = true;
        }
        PackagePackResult result;
        result.manifest = r.package.manifest;
        result.archive = dest;
        result.sha256 = r.package.sha256;
        result.tree = r.package.tree;
        result.signing = r.package.signing;
        result.size = r.bytes.size();
        out.packages.push_back(std::move(result));
    }
    if (changed) {
        std::ranges::sort(index.packages, {}, &PackageFeedEntry::file);
        ++index.generation;
        if (!write_signed_index(folder, index, key, error)) return false;
    }
    out.generation = index.generation;
    return true;
}

bool yank_package(std::string_view feed, std::string_view name, std::string_view version, std::string_view reason, bool undo, std::string_view key_file, std::string_view home,
                  YankResult& out, std::string& error) {
    out = YankResult{};
    const std::string folder = platform::normalize_as_used(feed);
    out.feed = folder;
    const std::string what = std::string(name) + " " + std::string(version);
    if (!undo && !reason_valid(reason)) {
        error = "a yank's reason is one line of 1 to 200 characters";
        return false;
    }
    if (!platform::is_directory(folder)) { error = folder + " is no folder feed"; return false; }
    platform::FileLock lock;
    if (!detail::lock_feed(folder, lock, error)) return false;
    const std::string index_file = platform::join(folder, std::string(kPackageIndex));
    for (const std::string& f : {index_file, platform::join(folder, std::string(kPackageIndexSignature)), platform::join(folder, next_signature())})
        if (!not_a_link(f, error)) return false;
    if (!platform::exists(index_file)) { error = "the feed " + folder + " holds no package index: jage package publish writes it"; return false; }
    PackageFeedIndex index;
    std::string text;
    std::vector<std::string> sigs;
    ExportKey verified;
    const std::vector<std::string> key_files = key_file.empty() ? std::vector<std::string>{} : std::vector<std::string>{std::string(key_file)};
    if (!detail::read_index_files(folder, text, sigs, error, kPackageIndex, kPackageIndexSignature) || !parse_feed(text, sigs, key_files, home, index, verified, error)) {
        error = "the package index of the feed " + folder + " does not read: " + error;
        return false;
    }
    SigningKey key;
    if (!detail::package_signing_key(index.access, {}, key, out.signing, error, kKindPackage)) return false;
    if (key.public_hex() != verified.public_key) {
        error = "JAGE_PACKAGE_SIGNING_KEY is not the key of class " + index.access + " that signs the package index of the feed " + folder + ": a yank is signed with that key";
        return false;
    }
    const auto entry = std::ranges::find_if(index.packages, [&](const PackageFeedEntry& e) { return e.name == name && e.version == version; });
    if (entry == index.packages.end()) { error = "the feed " + folder + " holds no " + what; return false; }
    if (undo && entry->yanked.empty()) { error = what + " is not yanked in the feed " + folder; return false; }
    const std::string now = undo ? std::string() : std::string(reason);
    if (entry->yanked != now) {
        entry->yanked = now;
        ++index.generation;
        if (!write_signed_index(folder, index, key, error)) return false;
    }
    out.generation = index.generation;
    out.entry = *entry;
    return true;
}

}  // namespace jage::build
