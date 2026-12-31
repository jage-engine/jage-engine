// Android's store bundle (manual 28, "Android store bundle"): module zips of the APK's inputs, bundletool, the zip rewritten, the JAR signature.
#include <algorithm>
#include <chrono>
#include <cstdio>

#include "jage/build/android.hpp"
#include "jage/build/codesign.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace jage::build::android {
namespace {

using core::json::Array;
using core::json::Object;
using core::json::Value;

constexpr std::string_view kPacks = "assets/packs/";

bool is_pack(std::string_view name) { return name.starts_with(kPacks) && name.ends_with(".jagepack") && name.find('/', kPacks.size()) == std::string_view::npos; }

// Returns "astc" or "etc2" when `name` is a mobile texture-format pack (e.g. assets/packs/jage.textures-astc.jagepack or -002.jagepack).
std::string_view texture_pack_format(std::string_view name) {
    if (!is_pack(name)) return {};
    const std::string_view stem = name.substr(kPacks.size(), name.size() - kPacks.size() - std::string_view(".jagepack").size());
    const auto matches = [&](std::string_view tag) {
        const std::size_t pos = stem.rfind(tag);
        if (pos == std::string_view::npos) return false;
        const std::string_view tail = stem.substr(pos + tag.size());
        if (tail.empty()) return true;
        if (tail.size() < 2 || tail[0] != '-') return false;
        for (std::size_t k = 1; k < tail.size(); ++k)
            if (tail[k] < '0' || tail[k] > '9') return false;
        return true;
    };
    if (matches(".textures-astc")) return "astc";
    if (matches(".textures-etc2")) return "etc2";
    return {};
}

std::string megabytes(std::uint64_t bytes) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f MB", static_cast<double>(bytes) / 1e6);
    return buf;
}

// A literal path as a bundletool glob (java.nio PathMatcher): its special characters escaped.
std::string literal_glob(std::string_view path) {
    std::string out;
    for (const char c : path) {
        if (c == '\\' || c == '*' || c == '?' || c == '[' || c == ']' || c == '{' || c == '}') out.push_back('\\');
        out.push_back(c);
    }
    return out;
}

std::string tail(const platform::ProcessResult& r) {
    std::string text = r.stderr_text.empty() ? r.stdout_text : r.stderr_text;
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.pop_back();
    if (text.size() > 2000) text = "..." + text.substr(text.size() - 2000);
    return text;
}

bool run_in(std::string_view what, const std::string& program, const std::vector<std::string>& args, const std::string& dir, std::span<const std::pair<std::string, std::string>> env, std::string& error) {
    std::vector<std::string_view> views(args.begin(), args.end());
    platform::ProcessResult r;
    if (!platform::run_tied(platform::ProgramClass::Toolchain, program, views, r, dir, env)) { error = std::string(what) + " (" + program + ") does not start"; return false; }
    if (r.exit_code == 0) return true;
    const std::string t = tail(r);
    error = std::string(what) + " failed with exit code " + std::to_string(r.exit_code) + (t.empty() ? std::string() : ":\n" + t);
    return false;
}

bool files_below(const std::string& dir, const std::string& rel, std::vector<std::string>& out, std::string& error) {
    std::vector<platform::FileInfo> entries;
    if (!platform::list_directory(dir, entries)) { error = "cannot read the folder " + dir + " to its end"; return false; }
    for (const platform::FileInfo& f : entries) {
        const std::string r = rel.empty() ? f.name : rel + "/" + f.name;
        if (!f.directory) out.push_back(r);
        else if (!files_below(platform::join(dir, f.name), r, out, error)) return false;
    }
    return true;
}

bool write_module(const std::string& path, std::vector<ZipEntry>& entries, std::string& error) {
    std::sort(entries.begin(), entries.end(), [](const ZipEntry& a, const ZipEntry& b) { return a.name < b.name; });
    std::vector<std::uint8_t> zip;
    if (!write_zip(entries, zip, error)) return false;
    if (platform::write_file(path, zip)) return true;
    error = "cannot write " + path;
    return false;
}

// aapt2's proto output of one manifest (and the app's resources for the base module) into `dir`.
bool proto_link(const Tools& t, const std::string& manifest, const std::vector<std::string>& extra, const std::string& dir, std::string& error) {
    (void)platform::remove_directory(dir);
    if (!platform::create_directories(dir)) { error = "cannot create " + dir; return false; }
    std::vector<std::string> link = {"link", "--proto-format", "--output-to-dir", "-o", dir, "-I", t.android_jar, "--manifest", manifest};
    link.insert(link.end(), extra.begin(), extra.end());
    return run_in("aapt2 link --proto-format", t.aapt2, link, {}, t.environment, error);
}

bool read_into(const std::string& path, std::string name, std::vector<ZipEntry>& out, std::string& error) {
    ZipEntry e{std::move(name), {}, false};
    if (!platform::read_file(path, e.data)) { error = "cannot read " + path; return false; }
    out.push_back(std::move(e));
    return true;
}

// The entries the stored_entry rule names stored below their module, the rest deflated where that is smaller.
bool deflated_in_bundle(std::string_view name) {
    const std::size_t slash = name.find('/');
    return !stored_entry(slash == std::string_view::npos ? name : name.substr(slash + 1));
}

bool jar_order(const std::string& path, std::string& error) {
    std::vector<ZipEntry> entries;
    {
        ZipTree tree;
        if (!tree.open(path, "", error)) return false;
        for (const std::string& n : tree.names()) {
            ZipEntry e{n, {}, n.starts_with("META-INF/") || deflated_in_bundle(n)};
            if (!tree.read(n, e.data)) { error = "cannot read " + n + " of " + path; return false; }
            entries.push_back(std::move(e));
        }
    }
    const auto rank = [](const std::string& n) { return n == "META-INF/MANIFEST.MF" ? 0 : n.starts_with("META-INF/") ? 1 : 2; };
    std::sort(entries.begin(), entries.end(), [&](const ZipEntry& a, const ZipEntry& b) { return rank(a.name) != rank(b.name) ? rank(a.name) < rank(b.name) : a.name < b.name; });
    std::vector<std::uint8_t> zip;
    if (!write_zip(entries, zip, error)) return false;
    if (platform::write_file(path, zip)) return true;
    error = "cannot write " + path;
    return false;
}

// The module zips, bundletool's bundle and the unsigned one: the payload several times over.
void remove_payload(const std::string& dir, const std::vector<BundleModule>& modules) {
    for (const BundleModule& m : modules) (void)platform::remove_file(platform::join(dir, m.name + ".zip"));
    (void)platform::remove_file(platform::join(dir, "bundle.aab"));
    (void)platform::remove_file(platform::join(dir, "unsigned.aab"));
}

}  // namespace

bool find_bundletool(std::string_view option, std::string_view tool_home, std::string& jar, std::string& missing, std::string_view sha256) {
    jar.clear();
    missing.clear();
    std::string path(option), from = "--bundletool";
    if (path.empty() && platform::get_env("JAGE_BUNDLETOOL", path) && !path.empty()) from = "JAGE_BUNDLETOOL";
    const ToolPart* part = tool_part("bundletool");
    std::string ignored;
    if (path.empty() && part != nullptr && !tool_home.empty() && quick_check_part(tool_home, *part, ignored)) {
        path = platform::join(tool_part_root(tool_home, *part, tool_host()), std::string(kBundletoolJar));
        from = "the module's part bundletool";
    }
    const std::string get = "install it with jage engine module install android --part bundletool, or pass --bundletool <file> or set JAGE_BUNDLETOOL to " +
                            std::string(kBundletoolJar) + " of github.com/google/bundletool/releases/tag/" + std::string(kBundletool);
    if (path.empty()) { missing = "an Android store bundle needs bundletool " + std::string(kBundletool) + ": " + get; return false; }
    // the file that is hashed is the file that runs: absolute, never relative to the bundle folder bundletool runs in
    const std::string absolute = platform::normalize(platform::absolute_path(path));
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(absolute, bytes)) { missing = "bundletool at " + absolute + " (" + from + ") cannot be read: " + get; return false; }
    if (const std::string have = core::sha256(bytes).hex(); have != sha256) {
        missing = absolute + " (" + from + ") is not bundletool " + std::string(kBundletool) + ": its SHA-256 is " + have + ", the pinned release's is " + std::string(sha256);
        return false;
    }
    jar = absolute;
    return true;
}

bool plan_bundle_modules(std::span<const ZipEntry> assets, std::uint64_t base_other, bool asset_packs, const BundleLimits& limits, std::vector<BundleModule>& out, std::string& error) {
    out.clear();
    std::vector<std::size_t> astc_packs, etc2_packs;
    std::uint64_t astc_bytes = 0, etc2_bytes = 0, non_tcf_total = base_other;
    for (std::size_t i = 0; i < assets.size(); ++i) {
        const std::string_view fmt = texture_pack_format(assets[i].name);
        if (fmt == "astc") { astc_packs.push_back(i); astc_bytes += assets[i].data.size(); }
        else if (fmt == "etc2") { etc2_packs.push_back(i); etc2_bytes += assets[i].data.size(); }
        else non_tcf_total += assets[i].data.size();
    }
    const bool has_tcf = !astc_packs.empty() && !etc2_packs.empty();
    const std::uint64_t all = has_tcf ? non_tcf_total : non_tcf_total + astc_bytes + etc2_bytes;
    BundleModule base{"base", {}, base_other};
    std::vector<std::size_t> packs;
    for (std::size_t i = 0; i < assets.size(); ++i) {
        if (has_tcf && !texture_pack_format(assets[i].name).empty()) continue;
        if (is_pack(assets[i].name) && (asset_packs || all > limits.base)) packs.push_back(i);
        else {
            base.assets.push_back(i);
            base.raw += assets[i].data.size();
        }
    }
    if (base.raw > limits.base) {
        error = "the base module holds " + megabytes(base.raw) + " without any pack, over Google Play's " + megabytes(limits.base) +
                " for a base module: code and loose files alone pass it, move loose files into packs";
        return false;
    }
    std::sort(packs.begin(), packs.end(), [&](std::size_t a, std::size_t b) { return assets[a].name < assets[b].name; });
    out.push_back(std::move(base));
    for (const std::size_t i : packs) {
        const std::uint64_t size = assets[i].data.size();
        if (size > limits.asset_pack) {
            error = assets[i].name + " is " + megabytes(size) + ", over Google Play's " + megabytes(limits.asset_pack) + " for an asset pack: split it in packs.json";
            return false;
        }
        if (out.size() == 1 || out.back().raw + size > limits.asset_pack) {
            if (out.size() - 1 == limits.asset_packs) {
                error = "the packs need more than Google Play's " + std::to_string(limits.asset_packs) + " asset packs of " + megabytes(limits.asset_pack) + ": make the packs fewer or smaller";
                return false;
            }
            out.push_back(BundleModule{out.size() == 1 ? std::string(kAssetPack) : std::string(kAssetPack) + "_" + std::to_string(out.size()), {}, 0});
        }
        out.back().assets.push_back(i);
        out.back().raw += size;
    }
    std::uint64_t delivered_total = all;
    if (has_tcf) {
        const std::uint64_t tcf_delivered = std::max(astc_bytes, etc2_bytes);
        if (tcf_delivered > limits.asset_pack) {
            error = "the texture packs need " + megabytes(tcf_delivered) + " for one format, over Google Play's " + megabytes(limits.asset_pack) + " for an asset pack";
            return false;
        }
        if (out.size() - 1 == limits.asset_packs) {
            error = "the packs need more than Google Play's " + std::to_string(limits.asset_packs) + " asset packs of " + megabytes(limits.asset_pack) + ": make the packs fewer or smaller";
            return false;
        }
        std::vector<std::size_t> tcf = astc_packs;
        tcf.insert(tcf.end(), etc2_packs.begin(), etc2_packs.end());
        std::sort(tcf.begin(), tcf.end(), [&](std::size_t a, std::size_t b) { return assets[a].name < assets[b].name; });
        out.push_back(BundleModule{std::string(kTextureAssetPack), std::move(tcf), tcf_delivered, true});
        delivered_total += tcf_delivered;
    }
    if (delivered_total > limits.install_time) {
        error = "the app is " + megabytes(delivered_total) + " with its packs, over Google Play's " + megabytes(limits.install_time) + " for the base module and its install-time asset packs together";
        return false;
    }
    return true;
}

std::string bundle_config_json(std::span<const std::string> stored, bool texture_targeting) {
    Array globs;
    for (const std::string& path : stored) globs.emplace_back(literal_glob(path));
    Array dims;
    dims.emplace_back(Object{{"value", Value("ABI")}, {"negate", Value(true)}});
    if (texture_targeting) {
        dims.emplace_back(Object{
            {"value", Value("TEXTURE_COMPRESSION_FORMAT")},
            {"negate", Value(false)},
            {"suffixStripping", Value(Object{{"enabled", Value(true)}, {"defaultSuffix", Value("")}})}});
    }
    return core::json::write_line(Value(Object{
        {"optimizations", Value(Object{{"splitsConfig", Value(Object{{"splitDimension", Value(std::move(dims))}})},
                                       {"uncompressNativeLibraries", Value(Object{{"enabled", Value(true)}, {"alignment", Value("PAGE_ALIGNMENT_16K")}})}})},
        {"compression", Value(Object{{"uncompressedGlob", Value(std::move(globs))}})}}));
}

std::string asset_pack_manifest_xml(const ApkSettings& s, std::string_view pack) {
    return "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
           "<manifest xmlns:android=\"http://schemas.android.com/apk/res/android\" xmlns:dist=\"http://schemas.android.com/apk/distribution\"\n"
           "          package=\"" + s.package + "\" split=\"" + std::string(pack) + "\">\n"
           "    <dist:module dist:type=\"asset-pack\">\n"
           "        <dist:fusing dist:include=\"true\"/>\n"
           "        <dist:delivery><dist:install-time/></dist:delivery>\n"
           "    </dist:module>\n"
           "</manifest>\n";
}

bool package_bundle(const ApkJob& job, const PackageInputs& in, BundleResult& out, std::string& error) {
    const auto started = std::chrono::steady_clock::now();
    out = BundleResult{};
    const Tools& t = job.tools;
    const std::string work = platform::join(job.out, std::string(kWorkFolder)), dir = platform::join(work, std::string(kBundleFolder));
    const std::string target = platform::join(job.out, job.bundle.aab_name);
    // a failed build never leaves an earlier bundle that looks new
    (void)platform::remove_file(target);
    (void)platform::remove_directory(dir);
    if (!platform::create_directories(dir)) { error = "cannot create " + dir; return false; }
    // the app's manifest and resources in proto form, their ids those of the APK's binary link
    const std::string proto = platform::join(work, "linked-proto");
    std::vector<std::string> extra = {"--stable-ids", platform::join(work, "ids.txt")};
    extra.insert(extra.end(), in.link_inputs.begin(), in.link_inputs.end());
    if (!proto_link(t, platform::join(work, "AndroidManifest.xml"), extra, proto, error)) return false;
    // the APK's own entries: its dex files, libraries and assets, the asset index among them
    std::vector<ZipEntry> assets;
    std::vector<ZipEntry> base;
    std::uint64_t base_other = 0;
    for (const ZipEntry& e : in.entries) {
        if (e.name.starts_with("assets/")) assets.push_back(ZipEntry{e.name, e.data, false});
        else if (e.name.starts_with("lib/")) base.push_back(ZipEntry{e.name, e.data, false});
        else if (e.name.ends_with(".dex") && e.name.find('/') == std::string::npos) base.push_back(ZipEntry{"dex/" + e.name, e.data, false});
        else continue;
        if (!e.name.starts_with("assets/")) base_other += e.data.size();
    }
    std::vector<std::string> names;
    if (!files_below(proto, "", names, error)) return false;
    for (const std::string& n : names) {
        if (!read_into(platform::join(proto, n), n == "AndroidManifest.xml" ? std::string("manifest/AndroidManifest.xml") : n, base, error)) return false;
        base_other += base.back().data.size();
    }
    std::vector<BundleModule> modules;
    if (!plan_bundle_modules(assets, base_other, job.bundle.asset_packs, job.bundle.limits, modules, error)) return false;
    // what the APK stores stays stored in the APKs made from the bundle; libraries by uncompressNativeLibraries
    std::vector<std::string> stored;
    for (const ZipEntry& e : base) if (!e.name.starts_with("lib/") && !e.name.starts_with("manifest/") && e.name != "resources.pb" && stored_entry(e.name)) stored.push_back(e.name);
    for (const ZipEntry& e : assets) if (stored_entry(e.name)) stored.push_back(e.name);
    std::sort(stored.begin(), stored.end());
    const bool has_tcf = std::any_of(modules.begin(), modules.end(), [](const BundleModule& m) { return m.targeted_textures; });
    const std::string config = platform::join(dir, "BundleConfig.json");
    if (!platform::write_text(config, bundle_config_json(stored, has_tcf))) { error = "cannot write " + config; return false; }
    std::string list;
    for (const BundleModule& m : modules) {
        std::vector<ZipEntry> entries;
        if (m.name == "base") entries = std::move(base);
        else {
            const std::string manifest = platform::join(dir, m.name + "-AndroidManifest.xml"), linked = platform::join(dir, m.name + "-linked");
            if (!platform::write_text(manifest, asset_pack_manifest_xml(job.settings, m.name))) { error = "cannot write " + manifest; return false; }
            if (!proto_link(t, manifest, {}, linked, error) || !read_into(platform::join(linked, "AndroidManifest.xml"), "manifest/AndroidManifest.xml", entries, error)) return false;
            (void)platform::remove_directory(linked);
            (void)platform::remove_file(manifest);
            out.asset_packs.push_back(AssetPackResult{m.name, 0, m.assets.size()});
        }
        for (const std::size_t i : m.assets) {
            if (m.targeted_textures) {
                const std::string_view fmt = texture_pack_format(assets[i].name);
                const std::string file(assets[i].name.substr(kPacks.size()));
                entries.push_back(ZipEntry{"assets/packs#tcf_" + std::string(fmt) + "/" + file, assets[i].data, false});
                entries.push_back(std::move(assets[i]));
            } else {
                entries.push_back(std::move(assets[i]));
            }
        }
        if (!write_module(platform::join(dir, m.name + ".zip"), entries, error)) return false;
        list += (list.empty() ? "" : ",") + m.name + ".zip";
    }
    assets.clear();
    // the jar hashed when the options were checked, hashed again: the APK's build ran in between
    std::vector<std::uint8_t> jar;
    if (!platform::read_file(job.bundle.bundletool, jar) || core::sha256(jar).hex() != job.bundle.sha256) { error = job.bundle.bundletool + " changed after its check: it is no longer bundletool " + std::string(kBundletool); return false; }
    jar.clear();
    std::vector<std::pair<std::string, std::string>> env = t.environment;
    env.insert(env.end(), {{"JAVA_TOOL_OPTIONS", ""}, {"JDK_JAVA_OPTIONS", ""}, {"_JAVA_OPTIONS", ""}});
    // the working directory is the bundle folder: no path of this machine and no comma of one reaches an argument
    if (!run_in("bundletool build-bundle", t.java, {"-jar", job.bundle.bundletool, "build-bundle", "--modules=" + list, "--config=BundleConfig.json", "--output=bundle.aab", "--overwrite"}, dir, env, error)) {
        remove_payload(dir, modules);
        return false;
    }
    // bundletool's zip rewritten: entries by name, the build's date, the engine's deflate where it is smaller, so no byte depends on the JDK
    std::vector<ZipEntry> entries;
    {
        ZipTree tree;
        const std::string built = platform::join(dir, "bundle.aab");
        if (!platform::exists(built)) { error = "bundletool wrote no " + built; return false; }
        if (!tree.open(built, "", error)) return false;
        for (const std::string& n : tree.names()) {
            ZipEntry e{n, {}, deflated_in_bundle(n)};
            if (!tree.read(n, e.data)) { error = "cannot read " + n + " of bundletool's bundle"; return false; }
            entries.push_back(std::move(e));
        }
    }
    std::sort(entries.begin(), entries.end(), [](const ZipEntry& a, const ZipEntry& b) { return a.name < b.name; });
    for (const ZipEntry& e : entries) {
        const std::size_t slash = e.name.find('/');
        const std::string module = slash == std::string::npos ? std::string() : e.name.substr(0, slash);
        if (module == "base") out.base_size += e.data.size();
        for (AssetPackResult& p : out.asset_packs)
            if (p.name == module) p.size += e.data.size();
    }
    std::vector<std::uint8_t> zip;
    if (!write_zip(entries, zip, error)) return false;
    entries.clear();
    const std::string unsigned_aab = platform::join(dir, "unsigned.aab");
    if (!platform::write_file(unsigned_aab, zip)) { error = "cannot write " + unsigned_aab; return false; }
    zip.clear();
    // the upload key's JAR signature (Google Play signs the APKs it serves with the app signing key)
    codesign::Request r;
    r.path = unsigned_aab;
    r.out = target;
    r.kind = codesign::Kind::AndroidBundle;
    r.identity = job.signing.release() ? "keystore:" + job.signing.keystore : std::string(codesign::kDebugKey);
    r.android = {job.signing.alias, {job.signing.password_env, job.signing.password_file}, {}, kMinSdk, t.java, t.apksigner_jar, t.keytool, job.bundle.jarsigner ? t.jarsigner : std::string()};
    codesign::Report report;
    const bool signed_ok = codesign::sign(r, report, error);
    // the module zips and bundletool's output are the payload several times over, kept by neither a failed nor a signed bundle
    remove_payload(dir, modules);
    if (!signed_ok) { (void)platform::remove_file(target); return false; }
    out.key.assign(report.mode == codesign::Mode::Release ? "release" : "debug");
    out.signer.assign(job.bundle.jarsigner ? "jarsigner" : "apksigner");
    // the jarsigner layout: META-INF/MANIFEST.MF first and the signature files after it, which a JarInputStream reads before the entries
    if (!jar_order(target, error)) { (void)platform::remove_file(target); return false; }
    platform::FileInfo info;
    if (!platform::stat(target, info)) { error = "apksigner wrote no " + target; return false; }
    out.aab = target;
    out.size = info.size;
    out.milliseconds = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
    return true;
}

}  // namespace jage::build::android
