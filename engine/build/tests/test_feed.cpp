// Feeds of one class with signed indexes, the feed service with accounts and entitlements, and the client that reads them (manual 28, "Feeds").
// Keys and tokens are made by the test; the platforms and the vendor are invented.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "jage/assets/http.hpp"
#include "jage/build/export_install.hpp"
#include "jage/build/editor_packages.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/package_feed.hpp"
#include "jage/build/exporter.hpp"
#include "jage/build/feed.hpp"
#include "jage/build/feed_service.hpp"
#include "jage/build/pack.hpp"
#include "jage/build/tool_home.hpp"
#include "jage/build/zip.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/net.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/tls.hpp"
#include "jage/test/network.hpp"
#include "jage/test/test.hpp"

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <fcntl.h>
#include <io.h>
#include <share.h>
#include <sys/stat.h>
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <ncrypt.h>
#include <sddl.h>
#include <wincrypt.h>
#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif
#include <sspi.h>
#include <schannel.h>
#endif

namespace b = jage::build;
namespace p = jage::platform;
namespace http = jage::assets::http;
namespace json = jage::core::json;

namespace {

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

class Invented final : public b::Exporter {
public:
    Invented(std::string_view n, std::string_view d) : name_(n), display_(d) {}
    std::string_view name() const override { return name_; }
    std::string_view display_name() const override { return display_; }
    std::string_view family() const override { return "console"; }
    bool server() const override { return false; }
private:
    std::string_view name_, display_;
};
const Invented crate("crate", "Crate"), kiln("kiln", "Kiln"), vat("vat", "Vat");

std::string seed_hex(std::string_view text) { return jage::core::sha256(text).hex(); }
std::string dev_seed(std::string_view access) { return seed_hex("JAGE development export package key of the " + std::string(access) + " class; published in the engine source"); }
const std::string kVendorSeed = seed_hex("the invented vendor acme's key, made by the test");

std::string make_runtime(const std::string& dir, const std::string& platform_name) {
    (void)p::remove_directory(dir);
    JAGE_CHECK(p::create_directories(dir));
    JAGE_CHECK(p::write_text(p::join(dir, "runtime.json"), "{\"platform\": \"" + platform_name + "\", \"commit\": \"" + b::engine_commit_name() + "\", \"shaders\": \"precompiled\", \"graphics\": \"none\"}\n"));
    JAGE_CHECK(p::write_text(p::join(dir, "jage-player"), "stand-in player of " + platform_name));
    JAGE_CHECK(p::write_text(p::join(dir, "runtime-notices.json"), R"({"version": 1, "platform": ")" + platform_name + R"(", "entries": []})"));
    return dir;
}

struct EnvVar {
    EnvVar(std::string name, const std::string& value) : name_(std::move(name)) { had_ = p::get_env(name_, before_); JAGE_CHECK(p::set_env(name_, value)); }
    ~EnvVar() { if (had_) (void)p::set_env(name_, before_); else (void)p::unset_env(name_); }
    EnvVar(const EnvVar&) = delete;
    EnvVar& operator=(const EnvVar&) = delete;
    std::string name_, before_;
    bool had_ = false;
};

bool pack(const std::string& runtime, const std::string& feed, const std::string& access, const std::string& seed, b::ExportPackResult& r) {
    b::ExportPackOptions o;
    o.runtime = runtime;
    o.feed = feed;
    o.access = access;
    o.signing_key = seed;
    std::string error;
    const bool packed = b::pack_export(o, r, error);
    if (!packed) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(packed);
    return packed;
}

std::string read(const std::string& path) {
    std::string text;
    JAGE_CHECK(p::read_text(path, text));
    return text;
}

void replace(std::string& text, std::string_view from, std::string_view to) {
    const std::size_t at = text.find(from);
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) text.replace(at, from.size(), to);
}

// the feed's index changed by `edit` and signed again with `seed`
void resign_index(const std::string& feed, const std::function<void(std::string&)>& edit, const std::string& seed) {
    std::string text = read(p::join(feed, "index.json"));
    edit(text);
    b::SigningKey key;
    JAGE_CHECK(b::SigningKey::from_hex(seed, key));
    JAGE_CHECK(p::write_text(p::join(feed, "index.json"), text) && p::write_text(p::join(feed, "index.sig"), key.sign_hex(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())) + "\n"));
}

std::string install_error(const std::string& feed, const std::string& home, const std::string& platform_name, const std::string& key_file = {}) {
    b::ExportInstallOptions o;
    o.from = feed;
    o.home = home;
    o.platform = platform_name;
    o.key_file = key_file;
    b::InstalledExport x;
    std::string error;
    JAGE_CHECK(!b::install_export(o, x, error));
    return error;
}

std::string vendor_key_file(const std::string& path, const std::string& seed = kVendorSeed, const std::string& access = "nda:acme") {
    b::SigningKey key;
    JAGE_CHECK(b::SigningKey::from_hex(seed, key));
    JAGE_CHECK(p::write_text(path, b::write_export_key_file(b::ExportKey{access, key.public_hex(), false})));
    return path;
}

// what cmake --install writes, in small, of an invented commit
std::string make_install(const std::string& dir, const std::string& commit, const std::string& version = b::engine_version_name(), const std::string& module = {}) {
    const std::string system(jage::core::build_platform());
    (void)p::remove_directory(dir);
    JAGE_CHECK(p::create_directories(p::join(dir, "bin")) && p::create_directories(p::join(dir, "share/jage")));
    JAGE_CHECK(p::write_text(p::join(dir, "bin/jage"), "stand-in jage " + commit) && p::set_executable(p::join(dir, "bin/jage")));
    std::vector<std::uint8_t> launcher;
    const std::string launcher_file = p::join(dir, "bin/jage-launcher" + std::string(p::extension(JAGE_LAUNCHER)));
    JAGE_CHECK(p::read_file(JAGE_LAUNCHER, launcher) && p::write_file(launcher_file, launcher) && p::set_executable(launcher_file));
    JAGE_CHECK(p::write_text(p::join(dir, std::string(b::kEngineIdentity)), R"({"format": "jage-engine", "version": ")" + version + R"(", "commit": ")" + commit + R"(", "platform": ")" +
                                                                             system.substr(0, system.find('-')) + R"(", "system": ")" + system + R"(", "profile": "editor")" +
                                                                             (module.empty() ? "" : R"(, "modules": [{"name": ")" + module + R"(", "version": "1.0.0", "commit": "aaaaaaaaaaaa"}])") + "}\n"));
    return dir;
}

http::Request get(std::string_view path, std::string_view token = {}) {
    http::Request r;
    r.method = "GET";
    r.path = std::string(path);
    if (!token.empty()) r.headers.push_back(http::Header{"authorization", "Bearer " + std::string(token)});
    return r;
}

std::string body(const http::Response& r) { return std::string(r.body.begin(), r.body.end()); }
bool same(const http::Response& a, const http::Response& c) {
    if (a.status != c.status || a.body != c.body || a.content_type != c.content_type || a.headers.size() != c.headers.size()) return false;
    for (std::size_t i = 0; i < a.headers.size(); ++i) if (a.headers[i].name != c.headers[i].name || a.headers[i].value != c.headers[i].value) return false;
    return true;
}

// three class feeds: public crate, licensed kiln, nda:acme vat; accounts pub, lic and ven with their tokens
struct Fixture {
    jage::test::TempDir dir_owner;
    std::string dir, pub_feed, lic_feed, ven_feed, state, key_file;
    std::string pub_token, lic_token, ven_token;
    b::ExportPackResult crate_pkg, kiln_pkg, vat_pkg;
    std::atomic<std::int64_t> now{1900000000};
    bool ok = true;

    explicit Fixture(std::string_view tag) : dir_owner(tag, false), dir(dir_owner.path()) {
        const bool reg = b::register_exporter(crate) && b::register_exporter(kiln) && b::register_exporter(vat);
        JAGE_CHECK(reg);
        if (!reg) { ok = false; return; }
        pub_feed = p::join(dir, "feeds/public");
        lic_feed = p::join(dir, "feeds/licensed");
        ven_feed = p::join(dir, "feeds/acme");
        state = p::join(dir, "state");
        if (!pack(make_runtime(p::join(dir, "rt/crate"), "crate"), pub_feed, "public", dev_seed("public"), crate_pkg) ||
            !pack(make_runtime(p::join(dir, "rt/kiln"), "kiln"), lic_feed, "licensed", dev_seed("licensed"), kiln_pkg) ||
            !pack(make_runtime(p::join(dir, "rt/vat"), "vat"), ven_feed, "nda:acme", kVendorSeed, vat_pkg)) {
            ok = false;
            return;
        }
        key_file = vendor_key_file(p::join(dir, "acme-key.json"));
        std::string error;
        const auto step = [&](bool v) { if (!v) { std::printf("    %s\n", error.c_str()); ok = false; } JAGE_CHECK(v); return v; };
        for (const char* name : {"pub", "lic", "ven"}) if (!step(b::change_feed_account(state, b::FeedAccountChange::Add, name, {}, "operator-a", now, error))) return;
        if (!step(b::change_feed_account(state, b::FeedAccountChange::Grant, "pub", "public", "operator-a", now, error))) return;
        if (!step(b::change_feed_account(state, b::FeedAccountChange::Grant, "lic", "public", "operator-a", now, error))) return;
        if (!step(b::change_feed_account(state, b::FeedAccountChange::Grant, "lic", "licensed", "operator-a", now, error))) return;
        if (!step(b::change_feed_account(state, b::FeedAccountChange::Grant, "ven", "nda:acme", "operator-b", now, error))) return;
        std::int64_t expires = 0;
        if (!step(b::issue_feed_token(state, "pub", 1, "operator-a", now, pub_token, expires, error))) return;
        if (!step(b::issue_feed_token(state, "lic", 30, "operator-a", now, lic_token, expires, error))) return;
        (void)step(b::issue_feed_token(state, "ven", 30, "operator-b", now, ven_token, expires, error));
    }
    ~Fixture() {
        b::unregister_exporter("crate");
        b::unregister_exporter("kiln");
        b::unregister_exporter("vat");
    }
    b::FeedServiceConfig config() {
        b::FeedServiceConfig c;
        c.state = state;
        c.feeds = {{"public", pub_feed}, {"licensed", lic_feed}, {"nda:acme", ven_feed}};
        c.workers = 2;
        c.clock = [this] { return now.load(); };
        return c;
    }
    std::string token_file(const std::string& name, const std::string& token) {
        const std::string f = p::join(dir, name + ".token"), text = token + "\n";
        (void)p::remove_file(f);
        JAGE_CHECK(p::create_private(f, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size())));
        return f;
    }
};


// a request as bytes on a TCP connection to the service, the whole answer until it closes
std::string raw(std::uint16_t port, const std::string& request) {
    p::TcpStream c;
    if (!c.connect("127.0.0.1", port, 5000)) return {};
    c.set_timeout(10000);
    if (!c.send_all(request)) return {};
    std::string out;
    std::uint8_t buf[4096];
    for (std::ptrdiff_t n = 0; (n = c.recv_some(buf)) > 0;) out.append(reinterpret_cast<const char*>(buf), static_cast<std::size_t>(n));
    return out;
}

std::size_t count(const std::string& text, std::string_view part) {
    std::size_t n = 0;
    for (std::size_t at = text.find(part); at != std::string::npos; at = text.find(part, at + part.size())) ++n;
    return n;
}

// a mounted feed folder whose archive answers its first read with one package and every read after with another: a share changed under an install
struct SwapTree final : p::MountedTree {
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> files;
    std::string swapped;
    std::vector<std::uint8_t> first, later;
    mutable int reads = 0;
    const std::vector<std::uint8_t>* find(std::string_view r) const {
        if (r == swapped) return reads == 0 ? &first : &later;
        for (const auto& [name, bytes] : files) if (name == r) return &bytes;
        return nullptr;
    }
    bool read(std::string_view r, std::vector<std::uint8_t>& out) const override {
        const auto* b = find(r);
        if (b != nullptr) out = *b;
        if (r == swapped) ++reads;
        return b != nullptr;
    }
    bool stat(std::string_view r, p::FileInfo& out) const override {
        out = p::FileInfo{};
        if (r.empty()) { out.directory = true; return true; }
        const auto* b = find(r);
        if (b != nullptr) out.size = b->size();
        return b != nullptr;
    }
    bool list(std::string_view, std::vector<p::FileInfo>& out) const override { out.clear(); return true; }
};

std::vector<std::uint8_t> bytes_of_file(const std::string& path) {
    std::vector<std::uint8_t> b;
    JAGE_CHECK(p::read_file(path, b));
    return b;
}

// an archive rewritten with its entries changed by `change`; returns false without running `change` when reading fails
bool rezip(const std::string& from, const std::string& to, const std::function<void(std::vector<b::ZipEntry>&)>& change) {
    auto tree = std::make_shared<b::ZipTree>();
    std::string error;
    const bool opened = tree->open(from, "", error);
    JAGE_CHECK(opened);
    if (!opened) return false;
    std::vector<b::ZipEntry> entries;
    for (const std::string& n : tree->names()) {
        b::ZipEntry e{n, {}, n != b::kArchiveNames.manifest && n != b::kArchiveNames.signature};
        const bool got = tree->read(n, e.data);
        JAGE_CHECK(got);
        if (!got) return false;
        entries.push_back(std::move(e));
    }
    change(entries);
    std::vector<std::uint8_t> zip;
    const bool wrote = b::write_zip(entries, zip, error) && p::write_file(to, zip);
    JAGE_CHECK(wrote);
    return wrote;
}

std::string first_installed_runtime(const std::string& home, const std::string& platform_name) {
    std::string text;
    (void)p::read_text(p::join(p::join(p::join(home, b::engine_commit_name()), platform_name), "runtime/jage-player"), text);
    return text;
}

#if defined(_WIN32)
// an access list of one entry, protected from what the folders above hold
bool owner_only(const std::string& path) {
    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    const std::wstring w(path.begin(), path.end());
    if (::GetNamedSecurityInfoW(w.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &dacl, nullptr, &sd) != ERROR_SUCCESS) return false;
    SECURITY_DESCRIPTOR_CONTROL control = 0;
    DWORD revision = 0;
    const bool ok = ::GetSecurityDescriptorControl(sd, &control, &revision) != 0 && dacl != nullptr && (control & SE_DACL_PROTECTED) != 0 && dacl->AceCount == 1;
    ::LocalFree(sd);
    return ok;
}
#else
bool owner_only(const std::string& path) {
    struct stat mode{};
    return ::stat(path.c_str(), &mode) == 0 && (mode.st_mode & 0077) == 0;
}
#endif

#if defined(_WIN32)
constexpr std::string_view kJageProgram = "bin/jage.exe";
#else
constexpr std::string_view kJageProgram = "bin/jage";
#endif

// the folder of the engine <home>/current/selected names, resolved; empty when none is current
std::string current_engine(const std::string& home) {
    std::string folder, error;
    return b::current_engine_folder(home, folder, error) && !folder.empty() ? p::resolved_path(folder) : std::string();
}

// an install whose jage is the stand-in engine, answering as `cfg` says
std::string make_standin(const std::string& dir, const std::string& commit, const std::string& cfg, const std::string& version = b::engine_version_name(), const std::string& module = {}) {
    (void)make_install(dir, commit, version, module);
    (void)p::remove_file(p::join(dir, "bin/jage"));
    std::vector<std::uint8_t> exe;
    const std::string program = p::join(dir, std::string(kJageProgram));
    JAGE_CHECK(p::read_file(JAGE_STANDIN_ENGINE, exe) && p::write_file(program, exe) && p::set_executable(program));
    JAGE_CHECK(p::write_text(p::join(dir, "share/jage/standin.cfg"), cfg + "commit=" + commit + "\n"));
    return dir;
}

bool write_private(const std::string& path, const std::string& text) {
    (void)p::remove_file(path);
    const std::vector<std::uint8_t> bytes(text.begin(), text.end());
    return p::create_private(path, bytes);
}

std::int64_t wall_seconds() { return p::wall_ns() / 1000000000; }

// The service started over TLS; a refusal printed, and `skipped` alone in a session that cannot store user keys, where it is the listener's.
bool start_tls(b::FeedService& service, const b::FeedServiceConfig& config, bool& skipped) {
    std::string error;
    skipped = !p::tls_session_stores_user_keys();
    const bool up = service.start(config, "127.0.0.1", 0, error) && service.secure();
    if (!up) std::printf("    the TLS service did not start: %s\n", error.c_str());
    if (skipped) {
        JAGE_CHECK(!up && error == p::kTlsNoUserKeysRefusal);
        std::printf("    skipped: %s\n", std::string(p::kTlsNoUserKeys).c_str());
    }
    return up && !skipped;
}

// what the commands of a test print to stdout, into a file until it is read back
class StdoutFile {
public:
    explicit StdoutFile(std::string path) : path_(std::move(path)) {
        std::fflush(stdout);
#if defined(_WIN32)
        int fd = -1;
        if (::_sopen_s(&fd, path_.c_str(), _O_WRONLY | _O_CREAT | _O_TRUNC | _O_BINARY, _SH_DENYNO, _S_IREAD | _S_IWRITE) != 0) return;
        saved_ = ::_dup(::_fileno(stdout));
        (void)::_dup2(fd, ::_fileno(stdout));
        (void)::_close(fd);
#else
        const int fd = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (fd < 0) return;
        saved_ = ::dup(::fileno(stdout));
        (void)::dup2(fd, ::fileno(stdout));
        (void)::close(fd);
#endif
    }
    ~StdoutFile() { restore(); }
    StdoutFile(const StdoutFile&) = delete;
    StdoutFile& operator=(const StdoutFile&) = delete;
    std::string text() {
        restore();
        return read(path_);
    }
private:
    void restore() {
        if (saved_ < 0) return;
        std::fflush(stdout);
#if defined(_WIN32)
        (void)::_dup2(saved_, ::_fileno(stdout));
        (void)::_close(saved_);
#else
        (void)::dup2(saved_, ::fileno(stdout));
        (void)::close(saved_);
#endif
        saved_ = -1;
    }
    std::string path_;
    int saved_ = -1;
};
}  // namespace

JAGE_TEST(feed, a_class_feed_is_signed_and_a_tampered_older_or_mixed_index_is_refused) {
    Fixture f("feed-index");
    if (!f.ok) return;
    const std::string home = p::join(f.dir, "home");
    std::string error;
    // the index names its one class and its generation, signed with the class's key
    b::FeedIndex index;
    JAGE_CHECK(b::read_feed_index(f.pub_feed, {}, home, index, error) && index.access == "public" && index.generation == 1 && index.packages.size() == 1);
    JAGE_CHECK(p::exists(p::join(f.pub_feed, "index.sig")) && has(read(p::join(f.pub_feed, "index.json")), "\"generation\": 1"));
    const std::string old_text = read(p::join(f.pub_feed, "index.json")), old_sig = read(p::join(f.pub_feed, "index.sig"));
    b::ExportPackResult repacked;
    if (!pack(make_runtime(p::join(f.dir, "rt/crate"), "crate"), f.pub_feed, "public", dev_seed("public"), repacked)) return;
    JAGE_CHECK(b::read_feed_index(f.pub_feed, {}, home, index, error) && index.generation == 2);
    // a vendor feed reads only with the vendor's key
    JAGE_CHECK(!b::read_feed_index(f.ven_feed, {}, home, index, error) && has(error, "whose key this engine does not hold"));
    JAGE_CHECK(b::read_feed_index(f.ven_feed, f.key_file, home, index, error) && index.access == "nda:acme");

    // installed from the feed: generation 2 is remembered; the older index, validly signed, is refused as a downgrade until forgotten
    b::ExportInstallOptions io;
    io.from = f.pub_feed;
    io.platform = "crate";
    io.home = home;
    b::InstalledExport x;
    JAGE_CHECK(b::install_export(io, x, error));
    const std::string new_text = read(p::join(f.pub_feed, "index.json")), new_sig = read(p::join(f.pub_feed, "index.sig"));
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "index.json"), old_text) && p::write_text(p::join(f.pub_feed, "index.sig"), old_sig));
    JAGE_CHECK(has(install_error(f.pub_feed, home, "crate"), "at generation 1, and this user has read generation 2 of it: an older index is refused (a downgrade)"));
    JAGE_CHECK(b::forget_feed_generations(home, p::normalize(f.pub_feed), error) && b::install_export(io, x, error));
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "index.json"), new_text) && p::write_text(p::join(f.pub_feed, "index.sig"), new_sig));

    // a tampered index: one byte of a hash changed without the class's key
    std::string tampered = new_text;
    const std::size_t at = tampered.find(f.crate_pkg.sha256.substr(0, 8));
    JAGE_CHECK(at != std::string::npos);
    if (at != std::string::npos) tampered[at] = tampered[at] == '0' ? '1' : '0';
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "index.json"), tampered));
    JAGE_CHECK(has(install_error(f.pub_feed, home, "crate"), "the feed's index does not verify with the key of class public"));
    // the publisher's next write refuses it as well, rather than signing what someone else changed
    b::ExportPackOptions again;
    again.runtime = p::join(f.dir, "rt/crate");
    again.feed = f.pub_feed;
    again.signing_key = dev_seed("public");
    b::ExportPackResult refused_pack;
    JAGE_CHECK(!b::pack_export(again, refused_pack, error) && has(error, "does not verify with the key that signs this package"));
    // signed with another class's key, or naming a package of another class, or a path out of the folder
    resign_index(f.pub_feed, [](std::string&) {}, dev_seed("licensed"));
    JAGE_CHECK(has(install_error(f.pub_feed, home, "crate"), "does not verify with the key of class public"));
    resign_index(f.pub_feed, [](std::string& t) { replace(t, "\"class\": \"public\",\n      \"engine\"", "\"class\": \"licensed\",\n      \"engine\""); }, dev_seed("public"));
    JAGE_CHECK(has(install_error(f.pub_feed, home, "crate"), "of class licensed"));
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "index.json"), new_text) && p::write_text(p::join(f.pub_feed, "index.sig"), new_sig));
    resign_index(f.pub_feed, [&](std::string& t) { replace(t, "\"file\": \"crate-", "\"file\": \"../crate-"); }, dev_seed("public"));
    JAGE_CHECK(has(install_error(f.pub_feed, home, "crate"), "which is not in the feed's folder"));
    JAGE_CHECK(!b::feed_file_name_valid("../x.jageexport") && !b::feed_file_name_valid(".x.jageexport") && !b::feed_file_name_valid("a/b.jageexport") && !b::feed_file_name_valid("x%2e.jageexport") &&
               !b::feed_file_name_valid("x.json") && b::feed_file_name_valid("crate-0.1.0+abc.jageexport"));
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "index.json"), new_text) && p::write_text(p::join(f.pub_feed, "index.sig"), new_sig));

    // a package that is not of its feed's class: the licensed index names a public package under the licensed name, re-signed
    const std::string kiln_file(p::file_name(f.kiln_pkg.archive));
    const b::ExportPackResult public_kiln = [&] {
        b::ExportPackOptions o;
        o.runtime = p::join(f.dir, "rt/kiln");
        o.out = p::join(f.dir, "public-kiln.jageexport");
        o.signing_key = dev_seed("public");
        b::ExportPackResult r;
        JAGE_CHECK(b::pack_export(o, r, error));
        return r;
    }();
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(p::read_file(public_kiln.archive, bytes) && p::write_file(p::join(f.lic_feed, kiln_file), bytes));
    resign_index(f.lic_feed, [&](std::string& t) {
        replace(t, f.kiln_pkg.sha256, public_kiln.sha256);
        replace(t, "\"size\": " + std::to_string(f.kiln_pkg.size), "\"size\": " + std::to_string(public_kiln.size));
    }, dev_seed("licensed"));
    JAGE_CHECK(has(install_error(f.lic_feed, home, "kiln"), "of class public, listed for kiln in the feed of class licensed: refused"));

    // one class per feed: a licensed package into the public feed is refused, before its archive is copied
    b::ExportPackOptions mixed;
    mixed.runtime = p::join(f.dir, "rt/kiln");
    mixed.feed = f.pub_feed;
    mixed.access = "licensed";
    mixed.signing_key = dev_seed("licensed");
    b::ExportPackResult r;
    JAGE_CHECK(!b::pack_export(mixed, r, error) && has(error, "is the feed of class public: a package of licensed goes into a feed of its own class"));
    std::vector<b::FeedEntry> added;
    const std::vector<std::string> archives{public_kiln.archive};
    JAGE_CHECK(!b::add_to_feed(f.lic_feed, archives, {}, 0, added, error) && has(error, "is the feed of class licensed"));
    JAGE_CHECK(!p::exists(p::join(f.pub_feed, kiln_file)));
    const std::string crate_file(p::file_name(f.crate_pkg.archive));
    JAGE_CHECK(!b::add_to_feed(f.lic_feed, std::vector<std::string>{f.crate_pkg.archive}, {}, 0, added, error) && has(error, "is the feed of class licensed") && !p::exists(p::join(f.lic_feed, crate_file)));
    // an unsigned index of version 1 is neither read nor adopted by a writer
    const std::string v1 = p::join(f.dir, "feeds/v1");
    JAGE_CHECK(p::create_directories(v1) && p::write_text(p::join(v1, "index.json"), R"({"format": "jage-export-feed", "version": 1, "packages": []})"));
    JAGE_CHECK(!b::read_feed_index(v1, {}, home, index, error) && has(error, "carries no signature: an index of version 1"));
    JAGE_CHECK(!b::add_to_feed(v1, std::vector<std::string>{f.crate_pkg.archive}, {}, 0, added, error) && has(error, "unsigned index of version 1, which no writer adopts"));
}

JAGE_TEST(feed, the_service_shows_and_serves_each_account_only_its_classes_and_audits_every_grant_fetch_and_denial) {
    Fixture f("feed-service");
    if (!f.ok) return;
    b::FeedService service;
    b::FeedServiceConfig config = f.config();
    config.requests_per_minute = 40;
    config.failures_per_minute = 12;
    std::string error;
    const bool started = service.start(config, "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    const std::string vat_file(p::file_name(f.vat_pkg.archive)), kiln_file(p::file_name(f.kiln_pkg.archive)), crate_file(p::file_name(f.crate_pkg.archive));
    http::Response r, ref;

    // no token, a wrong one, an expired one: the same 401 whatever is asked, a hidden class's file included
    service.answer(get("/v1/packages/public/nothing.jageexport"), ref);
    JAGE_CHECK(ref.status == 401 && has(body(ref), "unauthorized"));
    for (const std::string& path : {std::string("/v1/index"), "/v1/packages/nda:acme/" + vat_file, std::string("/elsewhere")}) {
        service.answer(get(path), r);
        JAGE_CHECK(same(r, ref));
        service.answer(get(path, std::string(64, 'a')), r);
        JAGE_CHECK(same(r, ref));
    }
    f.now += 86400;
    service.answer(get("/v1/index", f.pub_token), r);
    JAGE_CHECK(same(r, ref));
    f.now -= 86400;
    // a method other than GET: 401 without a token, 405 with one
    http::Request post = get("/v1/index", f.pub_token);
    post.method = "POST";
    service.answer(post, r);
    JAGE_CHECK(r.status == 405);

    // the public account's index: the public class and the licensed platforms it lacks, nothing of the vendor class
    service.answer(get("/v1/index", f.pub_token), r);
    const std::string pub_view = body(r);
    JAGE_CHECK(r.status == 200 && has(pub_view, "\"class\": \"public\"") && has(pub_view, crate_file) && has(pub_view, "\"licensed_platforms\"") && has(pub_view, "\"kiln\"") &&
               has(pub_view, "\"licensed_offers\""));
    JAGE_CHECK(!has(pub_view, "nda") && !has(pub_view, "acme") && !has(pub_view, "vat") && !has(pub_view, kiln_file));
    // a package of a class the account lacks gets the answer of one that does not exist
    service.answer(get("/v1/packages/public/nothing.jageexport", f.pub_token), ref);
    JAGE_CHECK(ref.status == 404);
    service.answer(get("/v1/packages/nda:acme/" + vat_file, f.pub_token), r);
    JAGE_CHECK(same(r, ref));
    service.answer(get("/v1/packages/licensed/" + kiln_file, f.pub_token), r);
    JAGE_CHECK(same(r, ref));
    service.answer(get("/v1/packages/licensed/" + crate_file, f.pub_token), r);
    JAGE_CHECK(same(r, ref));
    service.answer(get("/v1/packages/public/" + crate_file, f.pub_token), r);
    std::vector<std::uint8_t> bytes;
    JAGE_CHECK(r.status == 200 && p::read_file(f.crate_pkg.archive, bytes) && r.body == bytes);
    // path traversal and names that are no feed file: the not-found answer, and nothing read
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "keep-commits.txt"), "0a1b2c3d4e5f\n"));
    for (const char* path : {"/v1/packages/public/keep-commits.txt", "/v1/packages/public/../index.json", "/v1/packages/..%2Fpublic%2Findex.json", "/v1/packages/public/sub/x.jageexport", "/v1/packages/public/.x.jageexport",
                             "/v1/packages/public/index.json", "/v1/packages/public/..\\index.json", "/v1/packages/x.jageexport"}) {
        service.answer(get(path, f.pub_token), r);
        JAGE_CHECK(same(r, ref));
    }
    // the vendor account sees its class and fetches its file
    service.answer(get("/v1/index", f.ven_token), r);
    JAGE_CHECK(r.status == 200 && has(body(r), "\"class\": \"nda:acme\"") && has(body(r), vat_file) && !has(body(r), crate_file));
    service.answer(get("/v1/packages/nda:acme/" + vat_file, f.ven_token), r);
    JAGE_CHECK(r.status == 200 && p::read_file(f.vat_pkg.archive, bytes) && r.body == bytes);
    // a revoked class is gone at the next request
    JAGE_CHECK(b::change_feed_account(f.state, b::FeedAccountChange::Revoke, "ven", "nda:acme", "operator-b", f.now, error));
    service.answer(get("/v1/packages/nda:acme/" + vat_file, f.ven_token), r);
    JAGE_CHECK(same(r, ref));
    // a token issued again replaces the old one, which is refused from then on
    std::string fresh;
    std::int64_t until = 0;
    JAGE_CHECK(b::issue_feed_token(f.state, "ven", 30, "operator-b", f.now, fresh, until, error));
    service.answer(get("/v1/index", f.ven_token), r);
    JAGE_CHECK(r.status == 401);
    service.answer(get("/v1/index", fresh), r);
    JAGE_CHECK(r.status == 200);

    // rate limits: an account's requests per minute, then the refused tokens of all callers
    int ok = 0;
    for (int i = 0; i < 45; ++i) { service.answer(get("/v1/packages/public/nothing.jageexport", f.lic_token), r); ok += r.status == 404 ? 1 : 0; }
    JAGE_CHECK(ok == 40 && r.status == 429);
    f.now += 61;
    service.answer(get("/v1/index", f.lic_token), r);
    JAGE_CHECK(r.status == 200);
    int refused = 0;
    for (int i = 0; i < 14; ++i) { service.answer(get("/v1/index", "wrong-token"), r); refused += r.status == 401 ? 1 : 0; }
    JAGE_CHECK(refused <= 12 && r.status == 429);
    service.answer(get("/v1/index", f.pub_token), r);
    JAGE_CHECK(r.status == 200);

    // the audit: every grant with its operator, every fetch and denial; no token and no token hash anywhere in it
    const std::string audit = read(p::join(f.state, "audit.jsonl"));
    JAGE_CHECK(has(audit, "\"event\":\"grant\"") && has(audit, "\"by\":\"operator-b\"") && has(audit, "\"event\":\"revoke\"") && has(audit, "\"event\":\"token\""));
    JAGE_CHECK(has(audit, "\"event\":\"fetch\"") && has(audit, "\"reason\":\"not-entitled\"") && has(audit, "\"reason\":\"expired\"") && has(audit, "\"reason\":\"path\"") && has(audit, "\"reason\":\"rate\""));
    JAGE_CHECK(has(audit, "\"reason\":\"no-token\"") && has(audit, "\"reason\":\"bad-token\"") && has(audit, "\"reason\":\"method\""));
    for (const std::string& t : {f.pub_token, f.lic_token, f.ven_token}) JAGE_CHECK(!has(audit, t) && !has(audit, jage::core::sha256(t).hex()) && !has(read(p::join(f.state, "accounts.json")), t));
    // a service without TLS serves only this machine, and a folder is the feed of one class
    b::FeedService other;
    JAGE_CHECK(!other.start(config, "0.0.0.0", 0, error) && has(error, "refusing to serve without TLS"));
    config.feeds = {{"public", f.pub_feed}, {"licensed", f.pub_feed}};
    JAGE_CHECK(!other.start(config, "127.0.0.1", 0, error) && has(error, "is the feed of two classes"));
    config.feeds = {{"licensed", f.pub_feed}};
    JAGE_CHECK(!other.start(config, "127.0.0.1", 0, error) && has(error, "is the index of class public, configured as licensed"));
}

JAGE_TEST(feed, an_account_without_the_licensed_class_learns_only_platform_and_size_of_its_offers_and_never_a_vendor_class) {
    Fixture f("feed-offers");
    if (!f.ok) return;
    b::FeedService service;
    std::string error;
    const bool started = service.start(f.config(), "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    const auto ask = [&](const std::string& token, std::string_view version, std::string_view commit) {
        http::Request q = get("/v1/index", token);
        if (!version.empty()) q.headers.push_back(http::Header{"jage-engine-version", std::string(version)});
        if (!commit.empty()) q.headers.push_back(http::Header{"jage-engine-commit", std::string(commit)});
        http::Response r;
        service.answer(q, r);
        return r.status == 200 ? body(r) : std::string();
    };
    const auto offers_of = [](const std::string& view) {
        json::Value v;
        json::ParseError perr;
        const json::Value* offers = json::parse(view, v, perr) ? v.find("licensed_offers") : nullptr;
        return offers != nullptr && offers->type() == json::Type::Array ? offers->as_array() : json::Array{json::Value("absent")};
    };
    const std::string version(jage::core::version_name()), commit = b::engine_commit_name();
    // the engine that names itself learns the size of the package it would take and nothing else of it
    const json::Array offers = offers_of(ask(f.pub_token, version, commit));
    JAGE_CHECK(offers.size() == 1 && offers[0].type() == json::Type::Object && offers[0].as_object().size() == 2 && offers[0].find("platform") != nullptr &&
               offers[0].find("platform")->as_string() == "kiln" && offers[0].find("size") != nullptr && static_cast<std::uint64_t>(offers[0].find("size")->as_int()) == f.kiln_pkg.size);
    // an engine built outside a checkout is offered a package with a range, packed from an engine with the same modules or none
    const std::string index = read(p::join(f.lic_feed, "index.json")), index_signature = read(p::join(f.lic_feed, "index.sig")), modules = "-m0123456789ab";
    const auto ranged = [&](const std::string& packed_from) {
        resign_index(f.lic_feed, [&](std::string& t) {
            json::Value v;
            json::ParseError perr;
            JAGE_CHECK(json::parse(index, v, perr));
            json::Object& e = v.find("packages")->as_array().front().as_object();
            for (auto& [key, member] : e) if (key == "commit") member = json::Value(packed_from);
            e.emplace_back("compatible", json::Value(json::Object{{"from", json::Value("0.0.1")}, {"below", json::Value("999.0.0")}}));
            t = json::write(v);
        }, dev_seed("licensed"));
    };
    ranged(commit);
    JAGE_CHECK(offers_of(ask(f.pub_token, version, "unknown")).size() == 1 && offers_of(ask(f.pub_token, version, "unknown" + modules)).empty());
    ranged(commit + modules);
    JAGE_CHECK(offers_of(ask(f.pub_token, version, "unknown" + modules)).size() == 1 && offers_of(ask(f.pub_token, version, "unknown")).empty() && offers_of(ask(f.pub_token, version, "unknown-m0123")).empty());
    JAGE_CHECK(p::write_text(p::join(f.lic_feed, "index.json"), index) && p::write_text(p::join(f.lic_feed, "index.sig"), index_signature));
    // no headers, a version that is no SemVer, a commit that is no hex: no offer
    JAGE_CHECK(offers_of(ask(f.pub_token, {}, {})).empty() && offers_of(ask(f.pub_token, "x", commit)).empty() && offers_of(ask(f.pub_token, version, "abc def0")).empty());

    // a licensed index that also lists vendor packages, one for vat and one for kiln of another size, names none of them to any account outside the vendor class
    const std::uint64_t vendor_size = 987654321;
    const std::string vendor_file = "acme-vat.jageexport";
    JAGE_CHECK(p::write_text(p::join(f.lic_feed, vendor_file), "vendor bytes"));
    resign_index(f.lic_feed, [&](std::string& t) {
        json::Value v;
        json::ParseError perr;
        JAGE_CHECK(json::parse(t, v, perr));
        const auto vendor_copy = [&](std::string_view platform_name, std::string_view file, std::uint64_t size) {
            json::Value e = v.find("packages")->as_array().front();
            for (auto& [key, member] : e.as_object()) {
                if (key == "class") member = json::Value("nda:acme");
                if (key == "platform") member = json::Value(platform_name);
                if (key == "file") member = json::Value(file);
                if (key == "size") member = json::Value(size);
                if (key == "sequence") member = json::Value(std::uint64_t{1000});
            }
            return e;
        };
        json::Value vendor_vat = vendor_copy("vat", vendor_file, 12), shadow = vendor_copy("kiln", p::file_name(f.kiln_pkg.archive), vendor_size);
        v.find("packages")->as_array().push_back(std::move(vendor_vat));
        v.find("packages")->as_array().push_back(std::move(shadow));
        t = json::write(v);
    }, dev_seed("licensed"));
    for (const std::string& token : {f.pub_token, f.lic_token}) {
        const std::string view = ask(token, version, commit);
        JAGE_CHECK(!view.empty() && !has(view, "nda") && !has(view, "acme") && !has(view, "vat") && !has(view, std::to_string(vendor_size)));
    }
    http::Response r;
    service.answer(get("/v1/packages/licensed/" + vendor_file, f.lic_token), r);
    JAGE_CHECK(r.status == 404);
}

JAGE_TEST(feed, the_client_installs_only_what_its_account_may_get_over_the_loopback_and_refuses_a_foreign_key_or_an_older_index) {
    Fixture f("feed-client");
    if (!f.ok) return;
    b::FeedService service;
    std::string error;
    const bool started = service.start(f.config(), "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    std::atomic<bool> stop{false};
    jage::test::Thread thread([&] { service.serve(stop); });
    const std::string url = "http://127.0.0.1:" + std::to_string(service.port());
    const std::string home = p::join(f.dir, "home");
    b::FeedSource pub, ven, lic;
    JAGE_CHECK(b::resolve_feed(home, url, f.token_file("pub", f.pub_token), {}, pub, error) && b::resolve_feed(home, url + "/", f.token_file("ven", f.ven_token), {}, ven, error) &&
               b::resolve_feed(home, url, f.token_file("lic", f.lic_token), {}, lic, error));
    JAGE_CHECK(ven.location == url);
    // plain http to another machine is refused before a token is sent
    b::FeedSource remote;
    JAGE_CHECK(!b::resolve_feed(home, "http://192.0.2.1:8790", f.token_file("pub", f.pub_token), {}, remote, error) && has(error, "use https"));
    JAGE_CHECK(!b::resolve_feed(home, "http://127.0.0.1.example.net:8790", f.token_file("pub", f.pub_token), {}, remote, error) && has(error, "use https"));

    // the public account: the crate installs, kiln needs a licence, the vendor platform never appears
    b::FeedView view;
    JAGE_CHECK(b::read_feed_view(home, pub, {}, view, error) && view.account == "pub" && view.classes.size() == 1 && view.classes[0].access == "public" && view.needs_key.empty());
    JAGE_CHECK(view.licensed_platforms == std::vector<std::string>{"kiln"});
    b::InstalledExport x;
    JAGE_CHECK(b::install_export_from_feed(home, pub, "crate", {}, x, error) && x.manifest.platform == "crate" && x.manifest.access == "public");
    JAGE_CHECK(!b::install_export_from_feed(home, pub, "kiln", {}, x, error) && has(error, "offers this account no package of kiln"));
    JAGE_CHECK(!b::install_export_from_feed(home, pub, "vat", {}, x, error) && has(error, "offers this account no package of vat"));
    b::unregister_exporter("vat");
    std::vector<b::PlatformState> rows;
    std::vector<std::string> problems;
    const auto state_of = [&](std::string_view name) { for (const b::PlatformState& s : rows) if (s.platform == name) return s.state; return std::string("absent"); };
    JAGE_CHECK(b::platform_states(home, {pub}, {}, rows, problems, error) && problems.empty());
    JAGE_CHECK(state_of("crate") == "installed" && state_of("kiln") == "needs-licence" && state_of("vat") == "absent");
    // a row's size is the archive bytes of the index entry this engine would take, 0 for an installed one
    const auto size_of = [&](std::string_view name) { for (const b::PlatformState& s : rows) if (s.platform == name) return s.size; return std::uint64_t{0}; };
    const auto index_size = [&](const std::string& feed, const std::string& key, std::string_view name) {
        b::FeedIndex index;
        std::string why;
        const b::FeedEntry* e = b::read_feed_index(feed, key, home, index, why) ? b::choose_export(index.packages, name) : nullptr;
        return e != nullptr ? e->size : std::uint64_t{0};
    };
    JAGE_CHECK(index_size(f.lic_feed, {}, "kiln") > 0 && size_of("kiln") == index_size(f.lic_feed, {}, "kiln") && size_of("crate") == 0);
    // the vendor account without the vendor key: the class is named, nothing of it read; with the key, its platform is available and installs
    JAGE_CHECK(b::platform_states(home, {ven}, {}, rows, problems, error) && problems.empty());
    JAGE_CHECK(std::any_of(rows.begin(), rows.end(), [](const b::PlatformState& s) { return s.platform.empty() && s.state == "needs-key" && s.access == "nda:acme"; }) && state_of("vat") == "absent");
    JAGE_CHECK(b::register_exporter(vat));
    JAGE_CHECK(b::platform_states(home, {ven}, std::vector<std::string>{f.key_file}, rows, problems, error) && state_of("vat") == "available");
    JAGE_CHECK(index_size(f.ven_feed, f.key_file, "vat") > 0 && size_of("vat") == index_size(f.ven_feed, f.key_file, "vat"));
    JAGE_CHECK(b::install_export_from_feed(home, ven, "vat", std::vector<std::string>{f.key_file}, x, error) && x.manifest.access == "nda:acme" && x.signing == "vendor");
    JAGE_CHECK(b::install_export_from_feed(home, lic, "kiln", {}, x, error) && x.manifest.access == "licensed");
    // an engine from the service, as someone outside the company installs it with an account and its token
    b::EnginePackOptions ep;
    ep.root = make_install(p::join(f.dir, "install"), "a1b2c3d4e5f6");
    ep.feed = f.pub_feed;
    ep.signing_key = dev_seed("public");
    b::ExportPackResult engine_pkg;
    std::vector<b::EngineArchive> engine_archives;
    JAGE_CHECK(b::pack_engine(ep, engine_pkg, error, &engine_archives));
    const auto core = std::find_if(engine_archives.begin(), engine_archives.end(), [](const b::EngineArchive& a) { return a.part == b::kEngineCore; });
    JAGE_CHECK(core != engine_archives.end());
    if (core == engine_archives.end()) { stop = true; thread.join(); return; }
    // its progress: the download's reports rise to the archive's size, the last of them the whole archive, then verify and install
    struct Reports final : b::ProgressSink {
        std::vector<std::string> steps;
        std::vector<std::uint64_t> done, total;
        std::size_t stop_at = 0;  // the report that answers stop, 0: none
        bool report(std::string_view step, std::uint64_t d, std::uint64_t t) override {
            steps.emplace_back(step);
            done.push_back(d);
            total.push_back(t);
            return stop_at == 0 || steps.size() < stop_at;
        }
    };
    Reports reports;
    b::InstalledEngine engine;
    JAGE_CHECK(b::install_engine_from_feed(home, pub, b::EngineInstallOptions{}, engine, error, &reports) && engine.manifest.engine_commit == "a1b2c3d4e5f6" && engine.manifest.access == "public");
    const std::string archive_name = core->file;
    std::size_t downloads = 0;
    for (std::size_t i = 0; i < reports.steps.size() && reports.steps[i] == "download " + archive_name; ++i) {
        JAGE_CHECK(reports.total[i] == core->size && (i == 0 || reports.done[i] >= reports.done[i - 1]));
        ++downloads;
    }
    JAGE_CHECK(downloads >= 2 && reports.done[0] == 0 && reports.done[downloads - 1] == core->size);
    JAGE_CHECK(reports.steps.size() == downloads + 2 && reports.steps[downloads] == "verify " + archive_name && reports.steps[downloads + 1] == "install " + archive_name);
    // a sink that answers stop during the download: the install stops, nothing is installed
    Reports stopping;
    stopping.stop_at = 2;
    const std::string stop_home = p::join(f.dir, "home-stopped");
    b::FeedSource stop_pub;
    JAGE_CHECK(b::resolve_feed(stop_home, url, f.token_file("pub", f.pub_token), {}, stop_pub, error));
    JAGE_CHECK(!b::install_engine_from_feed(stop_home, stop_pub, b::EngineInstallOptions{}, engine, error, &stopping) && error == b::kProgressStopped);
    JAGE_CHECK(stopping.steps.size() == 2 && !p::exists(p::join(stop_home, "a1b2c3d4e5f6")));
    b::EngineInstallOptions other_commit;
    other_commit.commit = "ffff";
    JAGE_CHECK(!b::install_engine_from_feed(home, pub, other_commit, engine, error) && has(error, "offers this account no engine package for"));
    // a commit alone, as the refusal of a pinned project names it: from the configured feeds, and without one the answer names --from
    {
        const EnvVar own_home("JAGE_EXPORT_HOME", p::join(f.dir, "home-commit"));
        JAGE_CHECK(!b::install_engine_from_feeds({}, other_commit, engine, error) && has(error, "no feed is configured") && has(error, "--from"));
        JAGE_CHECK(b::add_feed_source({}, b::FeedSource{"lic", f.lic_feed, {}, {}}, error) && b::add_feed_source({}, b::FeedSource{"pub", f.pub_feed, {}, {}}, error));
        JAGE_CHECK(!b::install_engine_from_feeds({}, other_commit, engine, error) && has(error, "lic: ") && has(error, "pub: ") && has(error, "--from"));
        const jage::core::Command* const command = jage::core::find_command("engine");
        const std::string_view by_commit[] = {"install", "--commit", "a1b2c3d4e5f6"}, bare[] = {"install"};
        JAGE_CHECK(command != nullptr && jage::core::run_command(*command, by_commit) == 0 && jage::core::run_command(*command, bare) == 2);
        std::vector<b::InstalledEngine> installed;
        std::vector<std::string> refused;
        JAGE_CHECK(b::list_engines({}, installed, refused, error) && installed.size() == 1 && installed[0].manifest.engine_commit == "a1b2c3d4e5f6");
        const std::string version = installed.empty() ? std::string() : installed[0].manifest.engine_version;
        const std::string_view by_version[] = {"install", "--version", version}, no_version[] = {"install", "--version", "9.8.7"};
        JAGE_CHECK(command != nullptr && jage::core::run_command(*command, by_version) == 0 && jage::core::run_command(*command, no_version) == 1);
        // build metadata names no other release
        const std::string with_metadata = version + "+build.7";
        const std::string_view by_metadata[] = {"install", "--version", with_metadata};
        JAGE_CHECK(command != nullptr && jage::core::run_command(*command, by_metadata) == 0);
    }

    // an archive whose bytes are not those its index names, and a public package listed under the licensed index: refused before installing
    const std::string crate_path = p::join(f.pub_feed, std::string(p::file_name(f.crate_pkg.archive)));
    std::vector<std::uint8_t> original, changed;
    const bool read_crate = p::read_file(crate_path, original) && !original.empty();
    JAGE_CHECK(read_crate);
    if (!read_crate) { stop = true; thread.join(); return; }
    changed = original;
    changed[changed.size() / 2] ^= 1;
    JAGE_CHECK(p::write_file(crate_path, changed));
    const std::string other_home = p::join(f.dir, "home-other");
    JAGE_CHECK(!b::install_export_from_feed(other_home, pub, "crate", {}, x, error) && has(error, "with another size or SHA-256 than its index names"));
    JAGE_CHECK(p::write_file(crate_path, original));
    const std::string kiln_path = p::join(f.lic_feed, std::string(p::file_name(f.kiln_pkg.archive)));
    const std::string lic_index = read(p::join(f.lic_feed, "index.json")), lic_sig = read(p::join(f.lic_feed, "index.sig"));
    std::vector<std::uint8_t> kiln_bytes;
    JAGE_CHECK(p::read_file(kiln_path, kiln_bytes));
    {
        b::ExportPackOptions o;
        o.runtime = p::join(f.dir, "rt/kiln");
        o.out = p::join(f.dir, "public-kiln.jageexport");
        o.signing_key = dev_seed("public");
        b::ExportPackResult public_kiln;
        JAGE_CHECK(b::pack_export(o, public_kiln, error));
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(public_kiln.archive, bytes) && p::write_file(p::join(f.lic_feed, std::string(p::file_name(f.kiln_pkg.archive))), bytes));
        resign_index(f.lic_feed, [&](std::string& t) {
            replace(t, f.kiln_pkg.sha256, public_kiln.sha256);
            replace(t, "\"size\": " + std::to_string(f.kiln_pkg.size), "\"size\": " + std::to_string(public_kiln.size));
        }, dev_seed("licensed"));
    }
    JAGE_CHECK(!b::install_export_from_feed(other_home, lic, "kiln", {}, x, error) && has(error, "listed for kiln in the index of class licensed: refused"));
    JAGE_CHECK(p::write_file(kiln_path, kiln_bytes) && p::write_text(p::join(f.lic_feed, "index.json"), lic_index) && p::write_text(p::join(f.lic_feed, "index.sig"), lic_sig));
    // a wrong token
    b::FeedSource wrong = pub;
    wrong.token_file = f.token_file("wrong", std::string(64, 'b'));
    JAGE_CHECK(!b::read_feed_view(home, wrong, {}, view, error) && has(error, "refused the access token"));
    // a package whose key does not belong to its class: a manifest of nda:acme signed with the public key, listed in the vendor index
    {
        const EnvVar seed("JAGE_EXPORT_SIGNING_KEY", dev_seed("public"));
        b::ExportPackOptions o;
        o.runtime = p::join(f.dir, "rt/vat");
        o.out = p::join(f.dir, "forged-vat.jageexport");
        o.access = "nda:acme";
        b::ExportPackResult forged;
        JAGE_CHECK(b::pack_export(o, forged, error));
        const std::string vat_file(p::file_name(f.vat_pkg.archive));
        std::vector<std::uint8_t> bytes;
        JAGE_CHECK(p::read_file(forged.archive, bytes) && p::write_file(p::join(f.ven_feed, vat_file), bytes));
        resign_index(f.ven_feed, [&](std::string& t) {
            replace(t, f.vat_pkg.sha256, forged.sha256);
            replace(t, "\"size\": " + std::to_string(f.vat_pkg.size), "\"size\": " + std::to_string(forged.size));
        }, kVendorSeed);
    }
    JAGE_CHECK(!b::install_export_from_feed(home, ven, "vat", std::vector<std::string>{f.key_file}, x, error) && has(error, "does not verify with the key of class nda:acme"));
    // a tampered index served: refused before any package is fetched
    std::string text = read(p::join(f.pub_feed, "index.json"));
    const std::string good = text;
    replace(text, "\"platform\": \"crate\"", "\"platform\": \"crat2\"");
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "index.json"), text));
    JAGE_CHECK(!b::read_feed_view(home, pub, {}, view, error) && has(error, "does not verify with the key of class public"));
    // an older index, signed in its day, served after a newer one was read: a downgrade
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "index.json"), good));
    const std::string old_text = good, old_sig = read(p::join(f.pub_feed, "index.sig"));
    b::ExportPackResult repacked;
    if (!pack(make_runtime(p::join(f.dir, "rt/crate"), "crate"), f.pub_feed, "public", dev_seed("public"), repacked)) { stop = true; thread.join(); return; }
    JAGE_CHECK(b::read_feed_view(home, pub, {}, view, error) && b::install_export_from_feed(home, pub, "crate", {}, x, error));
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "index.json"), old_text) && p::write_text(p::join(f.pub_feed, "index.sig"), old_sig));
    JAGE_CHECK(!b::read_feed_view(home, pub, {}, view, error) && has(error, "an older index is refused (a downgrade)"));

    // over TLS where the platform has a listener: the service's certificate pinned
    if (p::tls_listener_available()) {
        std::vector<std::uint8_t> bundle;
        std::string pin;
        JAGE_CHECK(p::read_file(p::join(JAGE_TLS_FIXTURES, "localhost.p12"), bundle) && p::read_text(p::join(JAGE_TLS_FIXTURES, "localhost.sha256"), pin));
        while (!pin.empty() && (pin.back() == '\n' || pin.back() == '\r')) pin.pop_back();
        b::FeedServiceConfig tls = f.config();
        tls.tls_pkcs12 = bundle;
        tls.tls_password = "jage-test";
        b::FeedService secure;
        bool skipped = false;
        const bool up = start_tls(secure, tls, skipped);
        JAGE_CHECK(up || skipped);
        if (up) {
            std::atomic<bool> stop_tls{false};
            jage::test::Thread tls_thread([&] { secure.serve(stop_tls); });
            b::FeedSource s;
            JAGE_CHECK(b::resolve_feed(p::join(f.dir, "home-tls"), "https://127.0.0.1:" + std::to_string(secure.port()), f.token_file("lic", f.lic_token), pin, s, error));
            JAGE_CHECK(b::install_export_from_feed(p::join(f.dir, "home-tls"), s, "kiln", {}, x, error) && x.manifest.platform == "kiln");
            stop_tls = true;
            tls_thread.join();
        }
    } else if (!p::tls_available()) {
        b::FeedSource s;
        JAGE_CHECK(b::resolve_feed(p::join(f.dir, "home-tls"), "https://127.0.0.1:1", f.token_file("lic", f.lic_token), {}, s, error));
        JAGE_CHECK(!b::read_feed_view(p::join(f.dir, "home-tls"), s, {}, view, error) && has(error, p::tls_missing().sentence()) && has(error, "--from <file>") && has(error, "http://127.0.0.1:<port>"));
    }
    stop = true;
    thread.join();
}

#if defined(_WIN32)
namespace {

// The listener's key records: a file <pid>-<16 hex digits> per running listener that holds its key's name (manual 28, "TLS key on Windows").
std::string key_records() { return p::join(p::engine_data_directory(), "tls-keys"); }

// The key names of the records whose file name starts with `prefix`.
std::vector<std::wstring> recorded_keys(const std::string& prefix) {
    std::vector<std::wstring> out;
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(key_records(), entries)) return out;
    for (const p::FileInfo& e : entries) {
        std::string name;
        if (e.directory || e.name.rfind(prefix, 0) != 0 || !p::read_text(p::join(key_records(), e.name), name)) continue;
        std::wstring wide;
        for (const char c : name) wide += static_cast<wchar_t>(c);
        out.push_back(wide);
    }
    return out;
}

// Whether the key `name` opens in one CNG scope (0: the user's, NCRYPT_MACHINE_KEY_FLAG: the machine's).
bool key_exists(DWORD scope, const std::wstring& name) {
    NCRYPT_PROV_HANDLE provider = 0;
    if (::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) return false;
    NCRYPT_KEY_HANDLE key = 0;
    const bool found = ::NCryptOpenKey(provider, &key, name.c_str(), 0, scope | NCRYPT_SILENT_FLAG) == ERROR_SUCCESS;
    if (key != 0) ::NCryptFreeObject(key);
    ::NCryptFreeObject(provider);
    return found;
}

std::string ascii(const std::wstring& text) {
    std::string out;
    for (const wchar_t c : text) out += static_cast<char>(c);
    return out;
}

// What a user key's properties say: the SIDs its access list allows, whether that list is protected, its export policy, its integrity labels.
struct KeyFacts {
    bool read = false;
    std::vector<std::string> allowed;
    bool dacl_protected = false;
    DWORD export_policy = 0xffffffffu;
    bool label_read = false;
    std::vector<std::string> labels;  // "<level SID> <policy mask>" per mandatory label entry
};

std::string sid_text(PSID sid) {
    LPWSTR text = nullptr;
    if (::ConvertSidToStringSidW(sid, &text) == 0) return "?";
    std::string narrow;
    for (const wchar_t* c = text; *c != 0; ++c) narrow += static_cast<char>(*c);
    ::LocalFree(text);
    return narrow;
}

// The mandatory label entries of a key's system access list, read with LABEL_SECURITY_INFORMATION.
bool read_labels(NCRYPT_KEY_HANDLE key, std::vector<std::string>& labels) {
    const DWORD part = static_cast<DWORD>(LABEL_SECURITY_INFORMATION);
    DWORD size = 0;
    if (::NCryptGetProperty(key, NCRYPT_SECURITY_DESCR_PROPERTY, nullptr, 0, &size, part) != ERROR_SUCCESS || size == 0) return false;
    std::vector<std::uint8_t> descriptor(size);
    BOOL present = FALSE, defaulted = FALSE;
    PACL sacl = nullptr;
    if (::NCryptGetProperty(key, NCRYPT_SECURITY_DESCR_PROPERTY, descriptor.data(), size, &size, part) != ERROR_SUCCESS) return false;
    if (::GetSecurityDescriptorSacl(descriptor.data(), &present, &sacl, &defaulted) == 0) return false;
    if (present == FALSE || sacl == nullptr) return true;
    for (DWORD i = 0; i < sacl->AceCount; ++i) {
        void* ace = nullptr;
        if (::GetAce(sacl, i, &ace) == 0 || static_cast<ACE_HEADER*>(ace)->AceType != SYSTEM_MANDATORY_LABEL_ACE_TYPE) continue;
        auto* label = static_cast<SYSTEM_MANDATORY_LABEL_ACE*>(ace);
        labels.push_back(sid_text(&label->SidStart) + " " + std::to_string(label->Mask));
    }
    return true;
}

KeyFacts key_facts(const std::wstring& key_name) {
    KeyFacts facts;
    NCRYPT_PROV_HANDLE provider = 0;
    NCRYPT_KEY_HANDLE key = 0;
    if (::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) != ERROR_SUCCESS) return facts;
    if (::NCryptOpenKey(provider, &key, key_name.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS) {
        const DWORD part = static_cast<DWORD>(DACL_SECURITY_INFORMATION);
        DWORD size = 0;
        DWORD policy_size = 0;
        if (::NCryptGetProperty(key, NCRYPT_EXPORT_POLICY_PROPERTY, reinterpret_cast<PBYTE>(&facts.export_policy), sizeof facts.export_policy, &policy_size, 0) != ERROR_SUCCESS) facts.export_policy = 0xffffffffu;
        if (::NCryptGetProperty(key, NCRYPT_SECURITY_DESCR_PROPERTY, nullptr, 0, &size, part) == ERROR_SUCCESS && size > 0) {
            std::vector<std::uint8_t> descriptor(size);
            BOOL present = FALSE, defaulted = FALSE;
            PACL dacl = nullptr;
            SECURITY_DESCRIPTOR_CONTROL control = 0;
            DWORD revision = 0;
            if (::NCryptGetProperty(key, NCRYPT_SECURITY_DESCR_PROPERTY, descriptor.data(), size, &size, part) == ERROR_SUCCESS &&
                ::GetSecurityDescriptorControl(descriptor.data(), &control, &revision) != 0 &&
                ::GetSecurityDescriptorDacl(descriptor.data(), &present, &dacl, &defaulted) != 0 && present != FALSE && dacl != nullptr) {
                facts.read = true;
                facts.dacl_protected = (control & SE_DACL_PROTECTED) != 0;
                for (DWORD i = 0; i < dacl->AceCount; ++i) {
                    void* ace = nullptr;
                    if (::GetAce(dacl, i, &ace) == 0 || static_cast<ACE_HEADER*>(ace)->AceType != ACCESS_ALLOWED_ACE_TYPE) { facts.allowed.emplace_back("?"); continue; }
                    facts.allowed.push_back(sid_text(&static_cast<ACCESS_ALLOWED_ACE*>(ace)->SidStart));
                }
            }
        }
        facts.label_read = read_labels(key, facts.labels);
        ::NCryptFreeObject(key);
    }
    ::NCryptFreeObject(provider);
    return facts;
}

// A finalized key in the user's store under `name`, given the listener's access list after finalize as the listener does, so this session can
// delete it again; prints the status of each step when one fails.
bool plant_key(NCRYPT_PROV_HANDLE provider, const std::wstring& name) {
    NCRYPT_KEY_HANDLE planted = 0;
    const SECURITY_STATUS created = ::NCryptCreatePersistedKey(provider, &planted, NCRYPT_ECDSA_P256_ALGORITHM, name.c_str(), 0, NCRYPT_OVERWRITE_KEY_FLAG);
    if (created != ERROR_SUCCESS) { std::printf("    planting: create 0x%08lX\n", static_cast<unsigned long>(created)); return false; }
    const SECURITY_STATUS finalized = ::NCryptFinalizeKey(planted, NCRYPT_SILENT_FLAG);
    std::wstring sid;
    for (const char c : p::process_user_sid()) sid += static_cast<wchar_t>(c);
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    ULONG descriptor_size = 0;
    const bool converted = !sid.empty() && ::ConvertStringSecurityDescriptorToSecurityDescriptorW((L"D:P(A;;GA;;;" + sid + L")(A;;GA;;;SY)").c_str(), SDDL_REVISION_1, &descriptor, &descriptor_size) != 0;
    SECURITY_STATUS protected_status = -1;
    if (finalized == ERROR_SUCCESS && converted) protected_status = ::NCryptSetProperty(planted, NCRYPT_SECURITY_DESCR_PROPERTY, static_cast<PBYTE>(descriptor), descriptor_size, static_cast<DWORD>(DACL_SECURITY_INFORMATION) | NCRYPT_SILENT_FLAG);
    if (descriptor != nullptr) ::LocalFree(descriptor);
    const bool ok = finalized == ERROR_SUCCESS && protected_status == ERROR_SUCCESS;
    if (!ok) std::printf("    planting: finalize 0x%08lX, user SID %s, access list 0x%08lX\n", static_cast<unsigned long>(finalized), converted ? "converted" : "missing", static_cast<unsigned long>(protected_status));
    if (!ok && ::NCryptDeleteKey(planted, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS) return false;
    ::NCryptFreeObject(planted);
    return ok;
}

void unplant_key(NCRYPT_PROV_HANDLE provider, const std::wstring& name) {
    NCRYPT_KEY_HANDLE key = 0;
    if (::NCryptOpenKey(provider, &key, name.c_str(), 0, NCRYPT_SILENT_FLAG) == ERROR_SUCCESS && ::NCryptDeleteKey(key, NCRYPT_SILENT_FLAG) != ERROR_SUCCESS) ::NCryptFreeObject(key);
}

const char* token_kind() {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) return "unknown";
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    const BOOL known = ::GetTokenInformation(token, TokenElevation, &elevation, sizeof elevation, &size);
    ::CloseHandle(token);
    BYTE administrators[SECURITY_MAX_SID_SIZE];
    DWORD size_of_sid = sizeof administrators;
    BOOL member = FALSE;
    const bool admin_known = ::CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, administrators, &size_of_sid) != 0 && ::CheckTokenMembership(nullptr, administrators, &member) != 0;
    const bool elevated = known != 0 && elevation.TokenIsElevated != 0;
    if (known == 0 || !admin_known) return "unknown";
    return elevated ? (member != FALSE ? "elevated, administrators enabled" : "elevated, administrators not enabled") : (member != FALSE ? "not elevated, administrators enabled" : "not elevated, administrators not enabled");
}

// An SChannel client handshake without validation; the server's certificate as SChannel hands it over, its store holding what the server sent.
PCCERT_CONTEXT served_certificate(std::uint16_t port) {
    p::TcpStream tcp;
    if (!tcp.connect("127.0.0.1", port, 5000)) return nullptr;
    tcp.set_timeout(5000);
    SCHANNEL_CRED cred{};
    cred.dwVersion = SCHANNEL_CRED_VERSION;
    cred.dwFlags = SCH_CRED_NO_DEFAULT_CREDS | SCH_CRED_MANUAL_CRED_VALIDATION;
    cred.grbitEnabledProtocols = SP_PROT_TLS1_2_CLIENT;
    CredHandle credentials{};
    if (::AcquireCredentialsHandleW(nullptr, const_cast<wchar_t*>(UNISP_NAME_W), SECPKG_CRED_OUTBOUND, nullptr, &cred, nullptr, nullptr, &credentials, nullptr) != SEC_E_OK) return nullptr;
    CtxtHandle context{};
    bool have_context = false;
    std::vector<std::uint8_t> in;
    wchar_t target[] = L"localhost";
    const ULONG flags = ISC_REQ_ALLOCATE_MEMORY | ISC_REQ_STREAM | ISC_REQ_CONFIDENTIALITY | ISC_REQ_SEQUENCE_DETECT | ISC_REQ_REPLAY_DETECT | ISC_REQ_MANUAL_CRED_VALIDATION;
    SECURITY_STATUS status = SEC_I_CONTINUE_NEEDED;
    for (int round = 0; round < 64 && (status == SEC_I_CONTINUE_NEEDED || status == SEC_E_INCOMPLETE_MESSAGE); ++round) {
        if (have_context && (in.empty() || status == SEC_E_INCOMPLETE_MESSAGE)) {
            std::uint8_t chunk[16384];
            const std::ptrdiff_t n = tcp.recv_some(chunk);
            if (n <= 0) { status = SEC_E_INTERNAL_ERROR; break; }
            in.insert(in.end(), chunk, chunk + n);
        }
        SecBuffer in_buffers[2] = {{static_cast<ULONG>(in.size()), SECBUFFER_TOKEN, in.data()}, {0, SECBUFFER_EMPTY, nullptr}};
        SecBufferDesc in_desc = {SECBUFFER_VERSION, 2, in_buffers};
        SecBuffer out_buffer = {0, SECBUFFER_TOKEN, nullptr};
        SecBufferDesc out_desc = {SECBUFFER_VERSION, 1, &out_buffer};
        ULONG attributes = 0;
        status = ::InitializeSecurityContextW(&credentials, have_context ? &context : nullptr, target, flags, 0, 0, have_context ? &in_desc : nullptr, 0, &context, &out_desc, &attributes, nullptr);
        if (status == SEC_E_INCOMPLETE_MESSAGE) continue;
        if (status == SEC_E_OK || status == SEC_I_CONTINUE_NEEDED) have_context = true;
        if (out_buffer.pvBuffer != nullptr) {
            const bool sent = tcp.send_all(std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(out_buffer.pvBuffer), out_buffer.cbBuffer));
            ::FreeContextBuffer(out_buffer.pvBuffer);
            if (!sent) status = SEC_E_INTERNAL_ERROR;
        }
        if (in_buffers[1].BufferType == SECBUFFER_EXTRA && in_buffers[1].cbBuffer > 0) in.erase(in.begin(), in.end() - static_cast<std::ptrdiff_t>(in_buffers[1].cbBuffer));
        else in.clear();
    }
    PCCERT_CONTEXT served = nullptr;
    if (status != SEC_E_OK || ::QueryContextAttributesW(&context, SECPKG_ATTR_REMOTE_CERT_CONTEXT, &served) != SEC_E_OK) served = nullptr;
    if (status != SEC_E_OK) std::printf("the test client's handshake ended with 0x%08lX\n", static_cast<unsigned long>(status));
    if (have_context) ::DeleteSecurityContext(&context);
    ::FreeCredentialsHandle(&credentials);
    return served;
}

// Whether the certificate `der` is in this account's Intermediate Certification Authorities store, the machine's for LocalSystem.
bool in_account_intermediates(const std::vector<std::uint8_t>& der) {
    const DWORD location = p::process_user_sid() == "S-1-5-18" ? static_cast<DWORD>(CERT_SYSTEM_STORE_LOCAL_MACHINE) : static_cast<DWORD>(CERT_SYSTEM_STORE_CURRENT_USER);
    HCERTSTORE store = ::CertOpenStore(CERT_STORE_PROV_SYSTEM_W, 0, 0, location | static_cast<DWORD>(CERT_STORE_READONLY_FLAG), L"CA");
    PCCERT_CONTEXT wanted = der.empty() ? nullptr : ::CertCreateCertificateContext(X509_ASN_ENCODING, der.data(), static_cast<DWORD>(der.size()));
    PCCERT_CONTEXT found = (store != nullptr && wanted != nullptr) ? ::CertFindCertificateInStore(store, X509_ASN_ENCODING, 0, CERT_FIND_EXISTING, wanted, nullptr) : nullptr;
    if (found != nullptr) ::CertFreeCertificateContext(found);
    if (wanted != nullptr) ::CertFreeCertificateContext(wanted);
    if (store != nullptr) ::CertCloseStore(store, 0);
    return found != nullptr;
}

// Builds the chain of `served` from what the server sent alone, with `root` the only trusted root; its length and trust errors.
bool chains_to_root(PCCERT_CONTEXT served, const std::vector<std::uint8_t>& root, DWORD& elements, DWORD& errors) {
    HCERTSTORE roots = ::CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, nullptr);
    if (roots == nullptr) return false;
    bool built = false;
    if (::CertAddEncodedCertificateToStore(roots, X509_ASN_ENCODING, root.data(), static_cast<DWORD>(root.size()), CERT_STORE_ADD_ALWAYS, nullptr) != FALSE) {
        CERT_CHAIN_ENGINE_CONFIG config{};
        config.cbSize = sizeof config;
        config.hExclusiveRoot = roots;
        HCERTCHAINENGINE engine = nullptr;
        if (::CertCreateCertificateChainEngine(&config, &engine) != FALSE) {
            CERT_CHAIN_PARA para{};
            para.cbSize = sizeof para;
            PCCERT_CHAIN_CONTEXT chain = nullptr;
            if (::CertGetCertificateChain(engine, served, nullptr, served->hCertStore, &para, CERT_CHAIN_CACHE_ONLY_URL_RETRIEVAL, nullptr, &chain) != FALSE) {
                built = true;
                errors = chain->TrustStatus.dwErrorStatus;
                elements = chain->cChain > 0 ? chain->rgpChain[0]->cElement : 0;
                ::CertFreeCertificateChain(chain);
            }
            ::CertFreeCertificateChainEngine(engine);
        }
    }
    ::CertCloseStore(roots, 0);
    return built;
}

}  // namespace

// The TLS listener's key: in the user's store alone under its import's name and a record of its process, for the user and LocalSystem only,
// deleted on close; a start deletes a key recorded for an ended process and keeps a live one's (manual 28, "TLS key on Windows").
JAGE_TEST(feed, the_windows_tls_key_is_a_recorded_user_key_while_the_listener_runs_and_a_dead_process_key_goes_at_the_next_start) {
    std::printf("    this session's token: %s\n", token_kind());
    std::vector<std::uint8_t> bundle;
    JAGE_CHECK(p::read_file(p::join(JAGE_TLS_FIXTURES, "localhost.p12"), bundle));
    const std::string own = std::to_string(p::current_process_id()) + "-";
    // records of a process that is gone (pid 4294967292 is never handed out) and of a live one (4, the System process)
    const std::string records = key_records();
    const std::string dead_record = p::join(records, "4294967292-0000000000000000"), live_record = p::join(records, "4-0000000000000000");
    const std::wstring dead = L"jage-tls-test-dead-" + std::to_wstring(p::current_process_id()), live = L"jage-tls-test-live-" + std::to_wstring(p::current_process_id());
    NCRYPT_PROV_HANDLE provider = 0;
    const bool opened = ::NCryptOpenStorageProvider(&provider, MS_KEY_STORAGE_PROVIDER, 0) == ERROR_SUCCESS;
    JAGE_CHECK(opened);
    if (!opened) return;
    if (!p::tls_session_stores_user_keys()) {
        // the refusal comes before the key store: a record of an ended process and its key name stay untouched
        JAGE_CHECK(p::create_directories(records) && p::write_text(dead_record, ascii(dead)));
        p::TlsListener listener;
        std::string error;
        JAGE_CHECK(!listener.listen("127.0.0.1", 0, bundle, "jage-test", error) && error == p::kTlsNoUserKeysRefusal);
        std::printf("    the TLS listener did not start: %s\n", error.c_str());
        JAGE_CHECK(p::exists(dead_record) && recorded_keys(own).empty());
        (void)p::remove_file(dead_record);
        ::NCryptFreeObject(provider);
        std::printf("    skipped: %s\n", std::string(p::kTlsNoUserKeys).c_str());
        return;
    }
    const bool planted = p::create_directories(records) && plant_key(provider, dead) && plant_key(provider, live) && p::write_text(dead_record, ascii(dead)) &&
                         p::write_text(live_record, ascii(live));
    JAGE_CHECK(planted);
    std::vector<std::wstring> mine;
    {
        p::TlsListener listener;
        std::string error;
        const bool up = listener.listen("127.0.0.1", 0, bundle, "jage-test", error);
        if (!up) std::printf("the TLS listener did not start: %s\n", error.c_str());
        if (!up) std::printf("    key label: not read, the listener did not start\n");
        JAGE_CHECK(up);
        mine = recorded_keys(own);
        JAGE_CHECK(mine.size() == 1);
        if (planted) {
            JAGE_CHECK(!key_exists(0, dead) && !p::exists(dead_record));
            JAGE_CHECK(key_exists(0, live) && p::exists(live_record));
        }
        if (mine.size() == 1) {
            JAGE_CHECK(key_exists(0, mine[0]) && !key_exists(NCRYPT_MACHINE_KEY_FLAG, mine[0]));
            KeyFacts facts = key_facts(mine[0]);
            std::sort(facts.allowed.begin(), facts.allowed.end());
            std::vector<std::string> expected{p::process_user_sid()};
            if (expected[0] != "S-1-5-18") expected.emplace_back("S-1-5-18");
            std::sort(expected.begin(), expected.end());
            JAGE_CHECK(facts.read && facts.allowed == expected);
            JAGE_CHECK(facts.dacl_protected);
            JAGE_CHECK(facts.export_policy == 0);
            // medium integrity (S-1-16-8192) with no write, read or execute up, so a low-integrity process of this user cannot use the key
            const std::string medium = "S-1-16-8192 " + std::to_string(SYSTEM_MANDATORY_LABEL_NO_WRITE_UP | SYSTEM_MANDATORY_LABEL_NO_READ_UP | SYSTEM_MANDATORY_LABEL_NO_EXECUTE_UP);
            if (facts.labels.empty()) std::printf("    key label: none (read %s)\n", facts.label_read ? "yes" : "no");
            for (const std::string& label : facts.labels) std::printf("    key label: %s\n", label.c_str());
            JAGE_CHECK(facts.label_read && facts.labels == std::vector<std::string>{medium});
        } else if (up) {
            std::printf("    key label: not read, %zu records of this process\n", mine.size());
        }
        // a handshake with the key works: a client that pins the bundle's certificate is accepted
        std::string pin;
        JAGE_CHECK(p::read_text(p::join(JAGE_TLS_FIXTURES, "localhost.sha256"), pin));
        p::TlsClientOptions options;
        options.pinned_sha256 = pin.substr(0, 64);
        p::TlsStream client, served;
        jage::test::Thread connector([&] { JAGE_CHECK(client.connect("127.0.0.1", listener.port(), options)); });
        JAGE_CHECK(listener.accept(served, 10000));
        connector.join();
    }
    JAGE_CHECK(recorded_keys(own).empty());
    for (const std::wstring& name : mine) JAGE_CHECK(!key_exists(0, name));
    unplant_key(provider, dead);
    unplant_key(provider, live);
    (void)p::remove_file(dead_record);
    (void)p::remove_file(live_record);
    ::NCryptFreeObject(provider);
}
#endif

// A bundle with an intermediate: the listener serves the leaf, and on Windows sends the intermediate with it, so a client that trusts only
// the root, which is not in the bundle, builds the whole chain from the handshake (fixtures/tls/make_chain.sh).
JAGE_TEST(feed, a_tls_bundle_with_an_intermediate_is_served_with_its_chain_to_a_client_that_trusts_only_the_root) {
    if (!p::tls_listener_available()) return;
    std::vector<std::uint8_t> bundle;
    std::string pin;
    const bool loaded = p::read_file(p::join(JAGE_TLS_FIXTURES, "chain.p12"), bundle) && p::read_text(p::join(JAGE_TLS_FIXTURES, "chain-leaf.sha256"), pin) && pin.size() >= 64;
    JAGE_CHECK(loaded);
    if (!loaded || !jage::test::tls_keys_storable(bundle)) return;
#if defined(_WIN32)
    std::vector<std::uint8_t> intermediate;
    JAGE_CHECK(p::read_file(p::join(JAGE_TLS_FIXTURES, "chain-intermediate.der"), intermediate));
    const bool there_before = in_account_intermediates(intermediate);
#endif
    p::TlsListener listener;
    std::string error;
    const bool up = listener.listen("127.0.0.1", 0, bundle, "jage-test", error);
    if (!up) std::printf("the TLS listener did not start: %s\n", error.c_str());
    JAGE_CHECK(up);
    if (!up) return;
    p::TlsClientOptions options;
    options.pinned_sha256 = pin.substr(0, 64);
    p::TlsStream client, served;
    jage::test::Thread connector([&] { JAGE_CHECK(client.connect("127.0.0.1", listener.port(), options)); });
    JAGE_CHECK(listener.accept(served, 10000));
    connector.join();
#if defined(_WIN32)
    std::vector<std::uint8_t> root;
    JAGE_CHECK(p::read_file(p::join(JAGE_TLS_FIXTURES, "chain-root.der"), root));
    PCCERT_CONTEXT leaf = served_certificate(listener.port());
    JAGE_CHECK(leaf != nullptr);
    if (leaf == nullptr) return;
    DWORD elements = 0, errors = 0, sent = 0;
    for (PCCERT_CONTEXT c = ::CertEnumCertificatesInStore(leaf->hCertStore, nullptr); c != nullptr; c = ::CertEnumCertificatesInStore(leaf->hCertStore, c)) ++sent;
    const bool built = chains_to_root(leaf, root, elements, errors);
    ::CertFreeCertificateContext(leaf);
    std::printf("    chain: %lu certificates sent, built %d, %lu elements, trust errors 0x%08lX\n", static_cast<unsigned long>(sent), built ? 1 : 0, static_cast<unsigned long>(elements), static_cast<unsigned long>(errors));
    // the leaf and the intermediate came in the handshake, so the chain does not rest on a store of this machine
    JAGE_CHECK(sent == 2);
    JAGE_CHECK(built && elements == 3 && errors == CERT_TRUST_NO_ERROR);
    // the last close takes out what the start added, and leaves one that was there before
    const bool there_serving = in_account_intermediates(intermediate);
    served.close();
    client.close();
    listener.close();
    const bool there_after = in_account_intermediates(intermediate);
    std::printf("    intermediate in the account's store: before %s, while serving %s, after close %s\n", there_before ? "yes" : "no", there_serving ? "yes" : "no", there_after ? "yes" : "no");
    JAGE_CHECK(there_serving && there_after == there_before);
#endif
}

JAGE_TEST(feed, accounts_and_feeds_change_through_the_cli_and_its_usage_refuses_what_it_lacks) {
    Fixture f("feed-cli");
    if (!f.ok) return;
    const jage::core::Command* server = jage::core::find_command("feed-server");
    const jage::core::Command* exp = jage::core::find_command("export");
    JAGE_CHECK(server != nullptr && exp != nullptr);
    if (server == nullptr || exp == nullptr) return;
    const auto run = [](const jage::core::Command& c, std::vector<std::string> args) {
        std::vector<std::string_view> v(args.begin(), args.end());
        return jage::core::run_command(c, v);
    };
    const std::string token = p::join(f.dir, "new.token");
    // an operator is named for every change; the token goes to a file, never to the screen
    JAGE_CHECK(run(*server, {"account", "add", "eve", "--state", f.state}) == 1);
    JAGE_CHECK(run(*server, {"account", "add", "eve", "--state", f.state, "--by", "operator-c"}) == 0);
    JAGE_CHECK(run(*server, {"account", "grant", "eve", "nda:acme", "--state", f.state, "--by", "operator-c"}) == 0);
    JAGE_CHECK(run(*server, {"account", "grant", "eve", "secret", "--state", f.state, "--by", "operator-c"}) == 1);
    JAGE_CHECK(run(*server, {"account", "token", "eve", "--state", f.state, "--by", "operator-c"}) == 2);
    JAGE_CHECK(run(*server, {"account", "token", "eve", "--state", f.state, "--by", "operator-c", "--out", token, "--days", "400"}) == 2);
    JAGE_CHECK(run(*server, {"account", "token", "eve", "--state", f.state, "--by", "operator-c", "--out", token, "--days", "7"}) == 0);
    std::string issued;
    JAGE_CHECK(p::read_text(token, issued) && issued.size() == 65 && !has(read(p::join(f.state, "audit.jsonl")), issued.substr(0, 64)));
#if !defined(_WIN32)
    struct stat mode{};
    JAGE_CHECK(::stat(token.c_str(), &mode) == 0 && (mode.st_mode & 0077) == 0);
#endif
    JAGE_CHECK(run(*server, {"account", "token", "eve", "--state", f.state, "--by", "operator-c", "--out", token}) == 1);
    JAGE_CHECK(run(*server, {"account", "remove", "eve", "--state", f.state, "--by", "operator-c"}) == 0 && run(*server, {"account", "list", "--state", f.state}) == 0);
    JAGE_CHECK(run(*server, {"serve", "--state", f.state}) == 2 && run(*server, {"serve", "--state", f.state, "--feed", "public"}) == 2);
    // the feeds of this user: a folder and a URL with its token file; plain http to another machine and a folder feed with a token are refused
    const EnvVar home("JAGE_EXPORT_HOME", p::join(f.dir, "home"));
    JAGE_CHECK(run(*exp, {"feeds", "add", "lan", f.pub_feed}) == 0 && run(*exp, {"feeds", "add", "lan", f.lic_feed}) == 1);
    JAGE_CHECK(run(*exp, {"feeds", "add", "far", "http://192.0.2.1:8790", "--token-file", token}) == 1 && run(*exp, {"feeds", "add", "odd", f.lic_feed, "--token-file", token}) == 1);
    JAGE_CHECK(run(*exp, {"feeds", "add", "svc", "https://127.0.0.1:9/", "--token-file", token}) == 0);
    std::vector<b::FeedSource> sources;
    std::string error;
    JAGE_CHECK(b::read_feed_sources({}, sources, error) && sources.size() == 2 && sources[1].location == "https://127.0.0.1:9" && sources[1].token_file == p::normalize(p::canonical_path(token)));
    JAGE_CHECK(!has(read(p::join(p::join(f.dir, "home"), "feeds.json")), issued.substr(0, 64)));
    // installed from the configured folder feed by name, and without --from from the first feed that has it
    JAGE_CHECK(run(*exp, {"install", "--from", p::join(f.dir, "no-such.jageexport")}) == 1);
    JAGE_CHECK(run(*exp, {"install", "crate", "--from", "lan"}) == 0 && run(*exp, {"remove", "crate"}) == 0 && run(*exp, {"install", "crate"}) == 0);
    JAGE_CHECK(run(*exp, {"available"}) == 1 && run(*exp, {"feeds", "remove", "svc"}) == 0 && run(*exp, {"available", "--json"}) == 0);
    JAGE_CHECK(run(*exp, {"feeds", "list"}) == 0 && run(*exp, {"feeds", "remove", "nothing"}) == 1 && run(*exp, {"feeds"}) == 2);
}

JAGE_TEST(feed, a_refused_head_gets_the_routes_answer_counts_against_the_rate_and_never_holds_a_worker) {
    Fixture f("feed-head");
    if (!f.ok) return;
    b::FeedService service;
    b::FeedServiceConfig config = f.config();
    config.workers = 1;
    config.requests_per_minute = 3;
    std::string error;
    const bool started = service.start(config, "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    std::atomic<bool> stop{false};
    jage::test::Thread thread([&] { service.serve(stop); });
    const std::uint16_t port = service.port();
    // without a token: the 401 of every route, in JSON with one challenge, whether the request carries a body or not
    const std::string get401 = raw(port, "GET /v1/index HTTP/1.1\r\nHost: x\r\n\r\n");
    const std::string post401 = raw(port, "POST /v1/packages/nda:acme/x.jageexport HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello");
    for (const std::string& r : {get401, post401}) {
        JAGE_CHECK(r.starts_with("HTTP/1.1 401 Unauthorized\r\n") && has(r, "Content-Type: application/json\r\n") && has(r, "{\"error\": \"unauthorized\"}") && count(r, "WWW-Authenticate") == 1);
    }
    // an account's requests with a body count against its rate like any other; over it the answer is 429 with Retry-After, and the audit records it once a minute
    const std::string post = "POST /v1/index HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer " + f.pub_token + "\r\nContent-Length: 2\r\n\r\nhi";
    for (int i = 0; i < 3; ++i) JAGE_CHECK(raw(port, post).starts_with("HTTP/1.1 405 "));
    const std::string over = raw(port, post);
    JAGE_CHECK(over.starts_with("HTTP/1.1 429 Too Many Requests\r\n") && has(over, "Retry-After: 60\r\n"));
    http::Response r;
    for (int i = 0; i < 5; ++i) { service.answer(get("/v1/index", f.pub_token), r); JAGE_CHECK(r.status == 429); }
    JAGE_CHECK(count(read(p::join(f.state, "audit.jsonl")), "\"reason\":\"rate\"") == 1);
    // a refused body trickled byte by byte holds the one worker for the head's time at most: an account's request behind it is answered
    std::atomic<bool> trickling{true};
    jage::test::Thread slow([&] {
        p::TcpStream c;
        if (!c.connect("127.0.0.1", port, 5000) || !c.send_all(std::string_view("POST /v1/index HTTP/1.1\r\nHost: x\r\nContent-Length: 1048576\r\n\r\n"))) return;
        for (int i = 0; i < 75 && trickling.load(); ++i) {
            if (!c.send_all(std::string_view("a"))) return;
            p::sleep_ns(400000000);
        }
    });
    p::sleep_ns(300000000);
    http::Options o;
    o.bearer = f.lic_token;
    o.timeout_ms = 15000;
    http::Response behind;
    JAGE_CHECK(http::request("GET", "http://127.0.0.1:" + std::to_string(port) + "/v1/index", {}, behind, o) && behind.status == 200);
    trickling = false;
    slow.join();
    stop = true;
    thread.join();
}

JAGE_TEST(feed, a_signature_is_verified_before_a_byte_of_what_it_signs_is_inflated_or_parsed) {
    Fixture f("feed-signature-first");
    if (!f.ok) return;
    const std::string home = p::join(f.dir, "home");
    std::string error;
    b::InstalledExport x;
    b::ExportInstallOptions io;
    io.home = home;
    // a manifest deflated in the archive is not inflated to learn whether its signature holds
    const std::string deflated = p::join(f.dir, "deflated.jageexport");
    if (!rezip(f.crate_pkg.archive, deflated, [](std::vector<b::ZipEntry>& e) { for (b::ZipEntry& z : e) if (z.name == b::kArchiveNames.manifest) z.deflate = true; })) return;
    io.from = deflated;
    JAGE_CHECK(!b::install_export(io, x, error) && has(error, "holds its manifest compressed"));
    // a manifest that is no JSON is refused by its signature, never by the parser
    const std::string garbled = p::join(f.dir, "garbled.jageexport");
    if (!rezip(f.crate_pkg.archive, garbled, [](std::vector<b::ZipEntry>& e) { for (b::ZipEntry& z : e) if (z.name == b::kArchiveNames.manifest) z.data.assign(64, '{'); })) return;
    io.from = garbled;
    JAGE_CHECK(!b::install_export(io, x, error) && has(error, "does not verify") && !has(error, "no JSON"));
    // an index larger than an index can be is refused unread
    const std::string text = read(p::join(f.pub_feed, "index.json"));
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "index.json"), std::string((std::size_t{16} << 20) + 1, ' ')));
    b::FeedIndex big;
    JAGE_CHECK(!b::read_feed_index(f.pub_feed, {}, home, big, error) && has(error, "larger than an index can be"));
    // the same for a folder feed's index
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "index.json"), std::string(64, '[')));
    b::FeedIndex index;
    JAGE_CHECK(!b::read_feed_index(f.pub_feed, {}, home, index, error) && has(error, "does not verify") && !has(error, "no JSON"));
    JAGE_CHECK(p::write_text(p::join(f.pub_feed, "index.json"), text));
}

JAGE_TEST(feed, an_install_and_a_publisher_use_the_very_bytes_they_verified) {
    Fixture f("feed-toctou");
    if (!f.ok) return;
    std::string error;
    const std::string crate_file(p::file_name(f.crate_pkg.archive));
    // the old package of the platform, validly signed, and the one the index names now: the share swaps them after the first read
    const std::vector<std::uint8_t> old_bytes = bytes_of_file(f.crate_pkg.archive);
    JAGE_CHECK(p::write_text(p::join(p::join(f.dir, "rt/crate"), "jage-player"), "the new player"));
    b::ExportPackResult fresh;
    if (!pack(p::join(f.dir, "rt/crate"), f.pub_feed, "public", dev_seed("public"), fresh)) return;
    auto share = std::make_shared<SwapTree>();
    share->files = {{"index.json", bytes_of_file(p::join(f.pub_feed, "index.json"))}, {"index.sig", bytes_of_file(p::join(f.pub_feed, "index.sig"))}};
    share->swapped = crate_file;
    share->first = bytes_of_file(fresh.archive);
    share->later = old_bytes;
    const std::string mounted = p::join(f.dir, "share");
    p::mount(mounted, share);
    b::ExportInstallOptions io;
    io.from = mounted;
    io.platform = "crate";
    io.home = p::join(f.dir, "home");
    b::InstalledExport x;
    JAGE_CHECK(b::install_export(io, x, error) && first_installed_runtime(io.home, "crate") == "the new player");
    // a publisher adds the archive it verified, not the one the file holds a moment later
    share->reads = 0;
    std::vector<b::FeedEntry> added;
    const std::string feed = p::join(f.dir, "feeds/copy");
    JAGE_CHECK(b::add_to_feed(feed, std::vector<std::string>{p::join(mounted, crate_file)}, {}, 0, added, error) && added.size() == 1 && added[0].sha256 == fresh.sha256);
    JAGE_CHECK(jage::core::sha256(bytes_of_file(p::join(feed, crate_file))).hex() == fresh.sha256);
    p::unmount(mounted);
}

JAGE_TEST(feed, a_token_file_the_state_and_the_package_home_are_their_owners_alone) {
    Fixture f("feed-private");
    if (!f.ok) return;
    const jage::core::Command* server = jage::core::find_command("feed-server");
    JAGE_CHECK(server != nullptr);
    if (server == nullptr) return;
    const auto run = [&](std::vector<std::string> args) {
        std::vector<std::string_view> v(args.begin(), args.end());
        return jage::core::run_command(*server, v);
    };
    // the token file made new and the owner's from its creation; never through a link someone planted
    const std::string token = p::join(f.dir, "studio.token");
    JAGE_CHECK(run({"account", "token", "pub", "--state", f.state, "--by", "operator-a", "--out", token}) == 0 && owner_only(token));
#if !defined(_WIN32)
    const std::string target = p::join(f.dir, "planted-target"), link = p::join(f.dir, "planted.token");
    JAGE_CHECK(::symlink(target.c_str(), link.c_str()) == 0);
    JAGE_CHECK(run({"account", "token", "pub", "--state", f.state, "--by", "operator-a", "--out", link}) == 1 && !p::exists(target));
#endif
    // an --out that cannot be created issues nothing: the account's token works on
    b::FeedService service;
    std::string error;
    JAGE_CHECK(service.start(f.config(), "127.0.0.1", 0, error));
    http::Response r;
    service.answer(get("/v1/index", f.lic_token), r);
    JAGE_CHECK(r.status == 200);
    JAGE_CHECK(run({"account", "token", "lic", "--state", f.state, "--by", "operator-a", "--out", p::join(f.dir, "no-such-folder/lic.token")}) == 1);
    service.answer(get("/v1/index", f.lic_token), r);
    JAGE_CHECK(r.status == 200);
    // a token file larger than a token is no token, refused before it is read whole
    const std::string huge = p::join(f.dir, "huge.token");
    JAGE_CHECK(write_private(huge, std::string(4096, 'a')));
    b::FeedSource src;
    b::FeedView view;
    JAGE_CHECK(b::resolve_feed(p::join(f.dir, "home-huge"), "http://127.0.0.1:" + std::to_string(service.port()), huge, {}, src, error) && !b::read_feed_view(p::join(f.dir, "home-huge"), src, {}, view, error) && has(error, "the token file " + huge + " is larger than 1024 bytes"));
    // the service's state and a user's package home are folders of their owner's own
    JAGE_CHECK(owner_only(f.state));
    const std::string home = p::join(f.dir, "home");
    b::ExportInstallOptions io;
    io.from = f.pub_feed;
    io.platform = "crate";
    io.home = home;
    b::InstalledExport x;
    JAGE_CHECK(b::install_export(io, x, error) && owner_only(home));
}

JAGE_TEST(feed, a_runtime_marks_its_executables_by_their_bytes_and_packs_alike_on_every_host) {
    Fixture f("feed-executable");
    if (!f.ok) return;
    const std::string rt = p::join(f.dir, "rt/crate");
    const std::string elf = std::string("\x7f" "ELF") + std::string(60, '\0');
    JAGE_CHECK(p::write_text(p::join(rt, "jage-player"), elf) && p::create_directories(p::join(rt, "tools")) && p::write_text(p::join(rt, "tools/run.sh"), "#!/bin/sh\nset -eu\nexit 0\n"));
    JAGE_CHECK(p::write_text(p::join(rt, "data.bin"), "data, executable on this host only") && p::set_executable(p::join(rt, "data.bin")));
    b::ExportPackOptions o;
    o.runtime = rt;
    o.out = p::join(f.dir, "one.jageexport");
    o.signing_key = dev_seed("public");
    b::ExportPackResult one, two;
    std::string error;
    JAGE_CHECK(b::pack_export(o, one, error));
    const auto executable = [&](std::string_view path) { for (const b::ExportFile& x : one.manifest.files) if (x.path == path) return x.executable; return false; };
    JAGE_CHECK(executable("runtime/jage-player") && executable("runtime/tools/run.sh") && !executable("runtime/data.bin"));
    // the same folder with other modes packs to the same bytes
    JAGE_CHECK(p::write_text(p::join(rt, "data.bin"), "data, executable on this host only") && p::set_executable(p::join(rt, "jage-player")));
    o.out = p::join(f.dir, "two.jageexport");
    JAGE_CHECK(b::pack_export(o, two, error) && two.sha256 == one.sha256);
}

JAGE_TEST(feed, an_install_replaces_a_whole_folder_and_a_removal_never_follows_a_link) {
    Fixture f("feed-replace");
    if (!f.ok) return;
    const std::string home = p::join(f.dir, "home"), commit = p::join(home, b::engine_commit_name());
    std::string error;
    b::ExportInstallOptions io;
    io.from = f.pub_feed;
    io.platform = "crate";
    io.home = home;
    b::InstalledExport x;
    JAGE_CHECK(b::install_export(io, x, error) && b::remove_export(home, "crate", error));
    // a link where a package stands: removed itself, what it points to stays
    const std::string outside = p::join(f.dir, "outside");
    JAGE_CHECK(p::create_directories(outside) && p::write_text(p::join(outside, "keep.txt"), "kept"));
    JAGE_CHECK(p::create_directory_link(outside, p::join(commit, "crate")));
    (void)b::remove_export(home, "crate", error);
    JAGE_CHECK(p::exists(p::join(outside, "keep.txt")) && !p::exists(p::join(commit, "crate")) && !p::is_link(p::join(commit, "crate")));
#if !defined(_WIN32)
    // an installed folder whose files cannot be deleted in place is replaced whole
    JAGE_CHECK(b::install_export(io, x, error) && ::chmod(p::join(commit, "crate/runtime").c_str(), 0555) == 0);
    const bool again = b::install_export(io, x, error);
    std::vector<std::string> mismatches;
    b::InstalledExport v;
    JAGE_CHECK(again && b::verify_export(home, "crate", v, mismatches, error) && mismatches.empty());
    std::vector<p::FileInfo> left;
    JAGE_CHECK(p::list_directory(commit, left));
    for (const p::FileInfo& e : left) (void)::chmod(p::join(p::join(commit, e.name), "runtime").c_str(), 0755);
#endif
    // a crash between the two renames of an install left the only whole copy aside: the next install puts it back first, a dead process's partial goes
    JAGE_CHECK(b::install_export(io, x, error) && p::rename(p::join(commit, "crate"), p::join(commit, ".crate.old-99999999")));
    JAGE_CHECK(p::create_directories(p::join(commit, ".crate.partial-99999998")));
    JAGE_CHECK(b::remove_export(home, "crate", error) && !p::exists(p::join(commit, ".crate.old-99999999")) && !p::exists(p::join(commit, ".crate.partial-99999998")) && !p::exists(p::join(commit, "crate")));
    // the vendor key is kept before the package stands where a build looks: no package without its key
    const std::string other = p::join(f.dir, "home-key");
    JAGE_CHECK(p::create_directories(other) && p::write_text(p::join(other, "keys"), "a file where the key folder goes"));
    b::ExportInstallOptions vo;
    vo.from = f.ven_feed;
    vo.platform = "vat";
    vo.home = other;
    vo.key_file = f.key_file;
    JAGE_CHECK(!b::install_export(vo, x, error) && !p::exists(p::join(p::join(other, b::engine_commit_name()), "vat")));
}

JAGE_TEST(feed, a_refusing_feed_stops_an_install_and_the_client_orders_the_classes_itself) {
    Fixture f("feed-fallback");
    if (!f.ok) return;
    const jage::core::Command* exp = jage::core::find_command("export");
    JAGE_CHECK(exp != nullptr);
    if (exp == nullptr) return;
    const auto run = [&](std::vector<std::string> args) {
        std::vector<std::string_view> v(args.begin(), args.end());
        return jage::core::run_command(*exp, v);
    };
    // a copy of the public feed whose index was changed: an install from the configured feeds stops there and never takes the next one's package
    const std::string tampered = p::join(f.dir, "feeds/tampered"), crate_file(p::file_name(f.crate_pkg.archive));
    JAGE_CHECK(p::create_directories(tampered));
    std::string text = read(p::join(f.pub_feed, "index.json"));
    JAGE_CHECK(p::write_text(p::join(tampered, "index.sig"), read(p::join(f.pub_feed, "index.sig"))) && p::write_file(p::join(tampered, crate_file), bytes_of_file(f.crate_pkg.archive)));
    replace(text, "\"generation\": 1", "\"generation\": 9");
    JAGE_CHECK(p::write_text(p::join(tampered, "index.json"), text));
    const EnvVar home("JAGE_EXPORT_HOME", p::join(f.dir, "home"));
    JAGE_CHECK(run({"feeds", "add", "first", tampered}) == 0 && run({"feeds", "add", "second", f.pub_feed}) == 0);
    JAGE_CHECK(run({"install", "crate"}) == 1);
    std::vector<b::InstalledExport> installed;
    std::vector<std::string> problems;
    std::string error;
    JAGE_CHECK(b::list_exports({}, installed, problems, error) && installed.empty());
    // a feed that offers nothing of the platform is passed over
    JAGE_CHECK(run({"feeds", "remove", "first"}) == 0 && run({"feeds", "add", "first", f.lic_feed}) == 0 && run({"feeds", "remove", "second"}) == 0 && run({"feeds", "add", "second", f.pub_feed}) == 0);
    JAGE_CHECK(run({"install", "crate"}) == 0);
    // a platform two classes offer installs from the client's first class, whatever order the service lists them in
    b::ExportPackResult repacked;
    if (!pack(make_runtime(p::join(f.dir, "rt/kiln-public"), "kiln"), f.pub_feed, "public", dev_seed("public"), repacked)) return;
    b::FeedService service;
    const bool started = service.start(f.config(), "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    std::atomic<bool> stop{false};
    jage::test::Thread thread([&] { service.serve(stop); });
    b::FeedSource lic;
    const std::string other = p::join(f.dir, "home-order");
    JAGE_CHECK(b::resolve_feed(other, "http://127.0.0.1:" + std::to_string(service.port()), f.token_file("lic", f.lic_token), {}, lic, error));
    b::InstalledExport x;
    JAGE_CHECK(b::install_export_from_feed(other, lic, "kiln", {}, x, error) && x.manifest.access == "licensed");
    stop = true;
    thread.join();
}

JAGE_TEST(feed, plain_http_goes_only_to_a_literal_loopback_address_and_a_url_carries_no_control_byte) {
    JAGE_CHECK(http::is_loopback_host("127.0.0.1") && http::is_loopback_host("127.255.1.2") && http::is_loopback_host("::1") && http::is_loopback_host("[::1]") && http::is_loopback_host("localhost"));
    JAGE_CHECK(!http::is_loopback_host("127.300.0.1") && !http::is_loopback_host("127.08.0.1") && !http::is_loopback_host("127.0.0") && !http::is_loopback_host("127.0.0.1.example.net"));
    const jage::test::TempDir dir_tmp_1("feed-loopback", false);
    const std::string& dir = dir_tmp_1.path();
    b::FeedSource s;
    std::string error;
    JAGE_CHECK(!b::resolve_feed(dir, "http://127.300.0.1:8790", {}, {}, s, error) && has(error, "use https"));
    JAGE_CHECK(!b::resolve_feed(dir, "http://127.08.0.1:8790", {}, {}, s, error) && has(error, "use https"));
    // an IPv6 literal in brackets, kept without them and given them back in the Host header
    http::Url u;
    JAGE_CHECK(http::parse_url("http://[::1]:8790/feed", u) && u.host == "::1" && u.port == 8790 && u.path == "/feed" && http::host_header(u) == "[::1]:8790");
    JAGE_CHECK(http::parse_url("http://[::1]", u) && u.host == "::1" && u.port == 80);
    JAGE_CHECK(b::resolve_feed(dir, "http://[::1]:8790", {}, {}, s, error));
    // no space or line break reaches a request line
    JAGE_CHECK(!http::parse_url("http://127.0.0.1:8790/a\r\nX-Injected: 1", u) && !http::parse_url("http://127.0.0.1:8790/a b", u) && !http::parse_url("http://127.0.0.1:87 90/", u));
    // the service binds an IPv4 address and says so for any other
    b::FeedService service;
    b::FeedServiceConfig config;
    config.state = p::join(dir, "state");
    JAGE_CHECK(!service.start(config, "::1", 0, error) && has(error, "IPv4"));
}

JAGE_TEST(feed, a_publisher_writes_its_index_under_a_lock_and_a_crash_between_its_steps_leaves_a_feed_that_reads) {
    Fixture f("feed-writes");
    if (!f.ok) return;
    const std::string home = p::join(f.dir, "home");
    std::string error;
    b::FeedIndex index;
    // a crash after index.json and before its signature moved in: the new signature beside it still verifies it, for readers and the next writer
    const std::string old_sig = read(p::join(f.pub_feed, "index.sig"));
    b::ExportPackResult repacked;
    if (!pack(make_runtime(p::join(f.dir, "rt/crate"), "crate"), f.pub_feed, "public", dev_seed("public"), repacked)) return;
    JAGE_CHECK(p::rename(p::join(f.pub_feed, "index.sig"), p::join(f.pub_feed, "index.sig.next")) && p::write_text(p::join(f.pub_feed, "index.sig"), old_sig));
    JAGE_CHECK(b::read_feed_index(f.pub_feed, {}, home, index, error) && index.generation == 2);
    if (!pack(make_runtime(p::join(f.dir, "rt/crate"), "crate"), f.pub_feed, "public", dev_seed("public"), repacked)) return;
    JAGE_CHECK(b::read_feed_index(f.pub_feed, {}, home, index, error) && index.generation == 3 && !p::exists(p::join(f.pub_feed, "index.sig.next")));
    // while another publisher holds the feed's lock, a write waits and then gives up, the index untouched
    p::FileLock held;
    JAGE_CHECK(held.acquire(p::join(f.pub_feed, "index.lock")));
    b::ExportPackOptions o;
    o.runtime = p::join(f.dir, "rt/crate");
    o.feed = f.pub_feed;
    o.signing_key = dev_seed("public");
    b::ExportPackResult r;
    JAGE_CHECK(!b::pack_export(o, r, error) && has(error, "another publisher writes the feed"));
    held.release();
    JAGE_CHECK(b::read_feed_index(f.pub_feed, {}, home, index, error) && index.generation == 3);
}


namespace {

int run_words(std::string_view command, const std::vector<std::string>& args) {
    const jage::core::Command* c = jage::core::find_command(command);
    JAGE_CHECK(c != nullptr);
    if (c == nullptr) return -1;
    const std::vector<std::string_view> v(args.begin(), args.end());
    return jage::core::run_command(*c, v);
}

// the n-th night's commit, as an index names it
std::string night_commit(int n) { return std::string(n < 10 ? "0" : "") + std::to_string(n) + "1b2c3d4e5f"; }

// the version of a build between two releases, whatever this engine's is
constexpr const char* kNightVersion = "0.1.0-dev";

bool pack_night(const std::string& dir, const std::string& platform_name, int n, b::ExportPackOptions o, const std::string& version = kNightVersion,
                const std::string& modules = {}, const std::string& module = {}) {
    o.runtime = make_runtime(dir, platform_name);
    o.engine_version = version;
    std::string json = read(p::join(o.runtime, "runtime.json")), error;
    replace(json, b::engine_commit_name(), night_commit(n) + modules);
    if (!module.empty()) replace(json, "\"shaders\"", "\"modules\": [{\"name\": \"" + module + "\"}], \"shaders\"");
    b::ExportPackResult r;
    const bool ok = p::write_text(p::join(o.runtime, "runtime.json"), json) && b::pack_export(o, r, error);
    if (!ok) std::printf("    %s\n", error.c_str());
    return ok;
}

// one runtime packed for each of `nights` commits into a file of its own
std::vector<std::string> night_archives(const std::string& dir, const std::string& platform_name, const std::string& access, int nights, const std::string& modules = {}, const std::string& module = {}) {
    std::vector<std::string> out;
    for (int n = 0; n < nights; ++n) {
        b::ExportPackOptions o;
        o.access = access;
        o.out = p::join(dir, "nights/" + access.substr(0, 3) + "/" + platform_name + std::to_string(n) + ".jageexport");
        JAGE_CHECK(pack_night(p::join(dir, "rt-night/" + platform_name), platform_name, n, o, kNightVersion, modules, module));
        out.push_back(o.out);
    }
    return out;
}

// the commits a feed holds of one kind and platform, sorted; every archive the index names is there
std::vector<std::string> feed_commits(const std::string& feed, std::string_view kind, std::string_view platform_name, const std::string& key = {}) {
    b::FeedIndex index;
    std::string error;
    JAGE_CHECK(b::read_feed_index(feed, key, {}, index, error));
    std::vector<std::string> out;
    for (const b::FeedEntry& e : index.packages) {
        if (e.kind != kind || e.platform != platform_name) continue;
        JAGE_CHECK(p::exists(p::join(feed, e.file)));
        out.push_back(e.engine_commit);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::vector<std::string> nights(std::vector<int> kept, int first, int last) {
    std::vector<std::string> out;
    for (const int n : kept) out.push_back(night_commit(n));
    for (int n = first; n <= last; ++n) out.push_back(night_commit(n));
    return out;
}

}  // namespace

// A feed of --keep 7 dropped the engine a game names after a week of nights, its export packages with it.
JAGE_TEST(feed, a_kept_commit_outlives_more_than_seven_newer_ones_in_every_class_kind_and_platform) {
    Fixture f("feed-keep");
    if (!f.ok) return;
    const EnvVar home("JAGE_EXPORT_HOME", p::join(f.dir, "home"));
    const std::string system(jage::core::build_platform()), full = night_commit(0) + "0123456789abcdef0123456789ab";
    constexpr int kNights = 10;
    for (const std::string& access : {std::string("public"), std::string("licensed"), std::string("nda:acme")}) {
        const bool vendor = access == "nda:acme";
        const EnvVar seed("JAGE_EXPORT_SIGNING_KEY", vendor ? kVendorSeed : dev_seed(access));
        const std::string feed = p::join(f.dir, "keep-" + access.substr(0, 3)), key = vendor ? f.key_file : std::string();
        const std::vector<std::string> a = night_archives(f.dir, "crate", access, kNights), c = night_archives(f.dir, "kiln", access, kNights);
        for (int n = 0; n < kNights; ++n) {
            std::vector<std::string> add{"add", a[static_cast<std::size_t>(n)], c[static_cast<std::size_t>(n)], "--feed", feed, "--keep", "7", "--keep-commit", full, "--keep-commit", night_commit(1).substr(0, 7)};
            if (vendor) { add.emplace_back("--key-file"); add.push_back(key); }
            JAGE_CHECK(run_words("export", add) == 0);
            if (vendor) continue;
            const std::string install = make_install(p::join(f.dir, "engine-night"), night_commit(n), kNightVersion);
            JAGE_CHECK(run_words("engine", {"pack", "--root", install, "--class", access, "--feed", feed, "--keep", "7", "--keep-commit", full, "--keep-commit", night_commit(1)}) == 0);
        }
        // the two kept ones do not count to the seven
        const std::vector<std::string> expected = nights({0, 1}, 3, 9);
        JAGE_CHECK(feed_commits(feed, "export", "crate", key) == expected && feed_commits(feed, "export", "kiln", key) == expected);
        if (vendor) continue;
        JAGE_CHECK(feed_commits(feed, "engine", system) == expected && feed_commits(feed, "engine", system + "-core") == expected);
    }
    // the same through export pack, which names this engine's version: a release's own build drops none of its packages
    const std::string packed = p::join(f.dir, "keep-pack");
    for (int n = 0; n < 4; ++n) {
        const std::string runtime = make_runtime(p::join(f.dir, "rt-pack"), "crate");
        std::string json = read(p::join(runtime, "runtime.json"));
        replace(json, b::engine_commit_name(), night_commit(n));
        JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), json));
        JAGE_CHECK(run_words("export", {"pack", "--runtime", runtime, "--feed", packed, "--keep", "1", "--keep-commit", night_commit(0)}) == 0);
    }
    const bool release = b::engine_version_name().find('-') == std::string::npos;
    JAGE_CHECK(feed_commits(packed, "export", "crate") == (release ? nights({}, 0, 3) : nights({0}, 3, 3)));
    // a commit that is none is a usage error of each command, and nothing is written
    const std::string unused = p::join(f.dir, "keep-unused"), runtime = p::join(f.dir, "rt/crate"), engine = make_install(p::join(f.dir, "engine-night"), night_commit(0));
    for (const std::string& bad : {std::string("main"), std::string("0a1b2c"), std::string("0A1B2C3D4E5F"), std::string(41, 'a')}) {
        StdoutFile out(p::join(f.dir, "usage.txt"));
        const int add = run_words("export", {"add", f.crate_pkg.archive, "--feed", unused, "--keep", "7", "--keep-commit", bad});
        const int pack_export = run_words("export", {"pack", "--runtime", runtime, "--feed", unused, "--keep", "7", "--keep-commit", bad});
        const int pack_engine = run_words("engine", {"pack", "--root", engine, "--feed", unused, "--keep", "7", "--keep-commit", bad});
        JAGE_CHECK(count(out.text(), "--keep-commit is a commit of 7 to 40 lower-case hex digits") == 3);
        JAGE_CHECK(add == 2 && pack_export == 2 && pack_engine == 2 && !p::exists(unused));
    }
}

// Released versions stay in the source for good, and the kept number counts only the builds between them.
JAGE_TEST(feed, a_released_version_never_leaves_and_does_not_count_to_the_newest_seven) {
    Fixture f("feed-keep-release");
    if (!f.ok) return;
    const EnvVar home("JAGE_EXPORT_HOME", p::join(f.dir, "home"));
    const std::string system(jage::core::build_platform()), feed = p::join(f.dir, "released"), list = p::join(feed, "keep-commits.txt");
    // 0.1.0, eight nights, 0.2.0, five nights; the second night is a game's
    const auto version = [](int n) { return std::string(n == 0 ? "0.1.0" : n < 9 ? "0.1.1-dev" : n == 9 ? "0.2.0" : "0.2.1-dev"); };
    JAGE_CHECK(p::create_directories(feed) && p::write_text(list, night_commit(2) + "\n"));
    std::string said;
    for (int n = 0; n < 15; ++n) {
        b::ExportPackOptions o;
        o.out = p::join(f.dir, "one/crate" + std::to_string(n) + ".jageexport");
        JAGE_CHECK(pack_night(p::join(f.dir, "rt-release"), "crate", n, o, version(n)));
        const std::string install = make_install(p::join(f.dir, "engine-release"), night_commit(n), version(n));
        JAGE_CHECK(run_words("engine", {"pack", "--root", install, "--feed", feed, "--keep", "7"}) == 0);
        StdoutFile out(p::join(f.dir, "said.txt"));
        const int code = run_words("export", {"add", o.out, "--feed", feed, "--keep", "7"});
        said = out.text();
        JAGE_CHECK(code == 0);
    }
    const std::vector<std::string> expected = nights({0, 2, 7, 8, 9}, 10, 14);
    JAGE_CHECK(feed_commits(feed, "export", "crate") == expected);
    JAGE_CHECK(feed_commits(feed, "engine", system) == expected && feed_commits(feed, "engine", system + "-core") == expected);
    JAGE_CHECK(has(said, "kept export crate of commit " + night_commit(0)) && has(said, ": 0.1.0 is a released version") && has(said, "kept export crate of commit " + night_commit(2)) && has(said, ": its commit is one to keep"));
    JAGE_CHECK(has(said, "dropped export crate of commit " + night_commit(6)));
    // the list gone, the game's night leaves and both releases stay
    JAGE_CHECK(p::remove_file(list));
    b::ExportPackOptions o;
    o.feed = feed;
    o.keep = 1;
    JAGE_CHECK(pack_night(p::join(f.dir, "rt-release"), "crate", 15, o, "0.2.1-dev") && feed_commits(feed, "export", "crate") == nights({0, 9}, 15, 15));
}

JAGE_TEST(feed, a_commit_of_the_feeds_keep_list_stays_and_one_taken_off_it_leaves_with_the_next_add) {
    Fixture f("feed-keep-list");
    if (!f.ok) return;
    const std::string feed = p::join(f.dir, "listed"), list = p::join(feed, "keep-commits.txt");
    const std::vector<std::string> a = night_archives(f.dir, "crate", "public", 13);
    std::string said;
    const auto add = [&](int n, const std::vector<std::string>& more = {}) {
        std::vector<std::string> args{"add", a[static_cast<std::size_t>(n)], "--feed", feed, "--keep", "7"};
        args.insert(args.end(), more.begin(), more.end());
        StdoutFile out(p::join(f.dir, "said.txt"));
        const int code = run_words("export", args);
        said = out.text();
        return code == 0;
    };
    JAGE_CHECK(p::create_directories(feed) && p::write_text(list, "# the engines the games name\r\n\r\n  " + night_commit(0) + "0123456789abcdef  # the first game\r\n" + night_commit(1).substr(0, 7) + "\n\t# none\n"));
    for (int n = 0; n < 9; ++n) JAGE_CHECK(add(n));
    JAGE_CHECK(feed_commits(feed, "export", "crate") == nights({}, 0, 8));
    // what left is named, and what stayed because it is kept
    JAGE_CHECK(add(9) && feed_commits(feed, "export", "crate") == nights({0, 1}, 3, 9));
    JAGE_CHECK(has(said, "dropped export crate of commit " + night_commit(2)) && has(said, "kept export crate of commit " + night_commit(0)) && has(said, "kept export crate of commit " + night_commit(1)) &&
               count(said, "dropped ") == 1 && count(said, "kept ") == 2);
    // the option beside the list: each keeps its own
    JAGE_CHECK(p::write_text(list, night_commit(1) + "\n"));
    JAGE_CHECK(add(10, {"--keep-commit", night_commit(3), "--json"}) && feed_commits(feed, "export", "crate") == nights({1, 3}, 4, 10));
    json::Value v;
    json::ParseError perr;
    JAGE_CHECK(json::parse(said, v, perr));
    const json::Value *dropped = v.find("dropped"), *kept = v.find("kept"), *warnings = v.find("warnings");
    JAGE_CHECK(dropped != nullptr && dropped->as_array().size() == 1 && kept != nullptr && kept->as_array().size() == 2 && warnings != nullptr && warnings->as_array().empty());
    // off the list, or without the option, a commit leaves with the next add; a feed without a list keeps the newest alone
    JAGE_CHECK(p::write_text(list, "# none\n") && add(11, {"--keep-commit", night_commit(1)}) && feed_commits(feed, "export", "crate") == nights({1}, 5, 11));
    JAGE_CHECK(p::remove_file(list) && add(12) && feed_commits(feed, "export", "crate") == nights({}, 6, 12));
    JAGE_CHECK(!p::exists(p::join(feed, "crate-" + std::string(kNightVersion) + "+" + night_commit(1) + ".jageexport")));
}

// An engine with modules is <commit>-m<12 digits>: a pin with them keeps it, one without them another engine.
JAGE_TEST(feed, a_kept_engine_with_modules_stays_by_its_whole_name) {
    Fixture f("feed-keep-modules");
    if (!f.ok) return;
    const std::string feed = p::join(f.dir, "modules"), modules = "-m0123456789ab", kept = night_commit(0) + modules;
    const std::vector<std::string> a = night_archives(f.dir, "crate", "public", 4, modules, "sea");
    JAGE_CHECK(b::feed_keep_commit_valid(kept) && !b::feed_keep_commit_valid(night_commit(0) + "-m0123") && !b::feed_keep_commit_valid("-m0123456789ab"));
    JAGE_CHECK(b::commit_pin_names(kept, night_commit(0) + "0123456789abcdef" + modules) && !b::commit_pin_names(kept, night_commit(0)));
    JAGE_CHECK(p::create_directories(feed) && p::write_text(p::join(feed, "keep-commits.txt"), kept + "\n" + night_commit(1) + "\n"));
    for (const std::string& archive : a) JAGE_CHECK(run_words("export", {"add", archive, "--feed", feed, "--keep", "1"}) == 0);
    JAGE_CHECK(feed_commits(feed, "export", "crate") == std::vector<std::string>({kept, night_commit(3) + modules}));
    // engines without modules are counted apart
    for (const std::string& archive : night_archives(f.dir, "crate", "public", 4)) JAGE_CHECK(run_words("export", {"add", archive, "--feed", feed, "--keep", "1"}) == 0);
    JAGE_CHECK(feed_commits(feed, "export", "crate") == std::vector<std::string>({kept, night_commit(1), night_commit(3), night_commit(3) + modules}));
    // and so are engines with other modules
    const std::string land = "-mfedcba987654";
    for (const std::string& archive : night_archives(f.dir, "crate", "public", 2, land, "land")) JAGE_CHECK(run_words("export", {"add", archive, "--feed", feed, "--keep", "1"}) == 0);
    JAGE_CHECK(feed_commits(feed, "export", "crate") == std::vector<std::string>({kept, night_commit(1), night_commit(1) + land, night_commit(3), night_commit(3) + modules}));
}

JAGE_TEST(feed, a_keep_list_that_does_not_read_lets_nothing_leave_the_feed_and_the_command_says_so) {
    Fixture f("feed-keep-broken");
    if (!f.ok) return;
    const std::string feed = p::join(f.dir, "broken"), list = p::join(feed, "keep-commits.txt");
    const std::vector<std::string> a = night_archives(f.dir, "crate", "public", 7);
    const auto add = [&](int n, std::string& said, bool as_json = false) {
        std::vector<std::string> args{"add", a[static_cast<std::size_t>(n)], "--feed", feed, "--keep", "1"};
        if (as_json) args.emplace_back("--json");
        StdoutFile out(p::join(f.dir, "said.txt"));
        const int code = run_words("export", args);
        said = out.text();
        return code == 0;
    };
    std::string said;
    JAGE_CHECK(add(0, said) && !has(said, "warning"));
    int n = 1;
    // a word, a commit cut short, two on a line, a file larger than a list can be
    for (const std::string& text : {night_commit(0) + "\nmain\n", std::string("0a1b2c\n"), night_commit(0) + " " + night_commit(1) + "\n", std::string(70000, '#')}) {
        JAGE_CHECK(p::write_text(list, text) && add(n, said, n == 2));
        JAGE_CHECK(has(said, "nothing left the feed") && has(said, "keep-commits.txt") && feed_commits(feed, "export", "crate") == nights({}, 0, n));
        ++n;
    }
    // a folder in its place
    JAGE_CHECK(p::remove_file(list) && p::create_directories(list) && add(n, said) && has(said, "nothing left the feed") && feed_commits(feed, "export", "crate") == nights({}, 0, n));
    // mended, the next add drops what waited
    JAGE_CHECK(p::remove_directory(list) && p::write_text(list, night_commit(2) + "\n") && add(6, said) && !has(said, "warning") && feed_commits(feed, "export", "crate") == nights({2}, 6, 6));
}

JAGE_TEST(feed, an_untrusted_or_unpinned_certificate_is_refused_and_an_audit_that_cannot_be_written_stops_what_it_records) {
    Fixture f("feed-closed");
    if (!f.ok) return;
    std::string error;
    if (p::tls_listener_available()) {
        std::vector<std::uint8_t> bundle;
        JAGE_CHECK(p::read_file(p::join(JAGE_TLS_FIXTURES, "localhost.p12"), bundle));
        b::FeedServiceConfig tls = f.config();
        tls.tls_pkcs12 = bundle;
        tls.tls_password = "jage-test";
        b::FeedService secure;
        bool skipped = false;
        const bool up = start_tls(secure, tls, skipped);
        JAGE_CHECK(up || skipped);
        if (up) {
            std::atomic<bool> stop{false};
            jage::test::Thread thread([&] { secure.serve(stop); });
            const std::string url = "https://127.0.0.1:" + std::to_string(secure.port());
            b::FeedSource s;
            b::FeedView view;
            // the test certificate is in no trust store: without its pin, and with another pin, nothing is read and no token is sent, and the feed refuses rather than is away
            bool away = false;
            JAGE_CHECK(b::resolve_feed(p::join(f.dir, "home"), url, f.token_file("pub", f.pub_token), {}, s, error) && !b::read_feed_view(p::join(f.dir, "home"), s, {}, view, error, false, &away));
            JAGE_CHECK(!away && has(error, "certificate that does not verify"));
            JAGE_CHECK(b::resolve_feed(p::join(f.dir, "home"), url, f.token_file("pub", f.pub_token), std::string(64, '0'), s, error) && !b::read_feed_view(p::join(f.dir, "home"), s, {}, view, error, false, &away));
            JAGE_CHECK(!away && has(error, "certificate that does not verify"));
            JAGE_CHECK(!has(read(p::join(f.state, "audit.jsonl")), "\"event\":\"index\""));
            stop = true;
            thread.join();
        }
    }
    // an audit that cannot be written: no index, no fetch, no grant
    b::FeedService service;
    JAGE_CHECK(service.start(f.config(), "127.0.0.1", 0, error));
    const std::string audit = p::join(f.state, "audit.jsonl");
    JAGE_CHECK(p::remove_file(audit) && p::create_directories(audit));
    http::Response r;
    service.answer(get("/v1/index", f.pub_token), r);
    JAGE_CHECK(r.status == 503);
    service.answer(get("/v1/packages/public/" + std::string(p::file_name(f.crate_pkg.archive)), f.pub_token), r);
    JAGE_CHECK(r.status == 503 && r.body.size() < 64);
    JAGE_CHECK(!b::change_feed_account(f.state, b::FeedAccountChange::Grant, "pub", "licensed", "operator-a", f.now, error) && has(error, "cannot write the audit"));
    std::vector<b::FeedAccount> accounts;
    JAGE_CHECK(b::feed_accounts(f.state, accounts, error) && std::none_of(accounts.begin(), accounts.end(), [](const b::FeedAccount& a) { return a.name == "pub" && a.classes.size() > 1; }));
}

JAGE_TEST(feed, a_vendor_key_rotated_asks_for_its_file_each_class_takes_its_own_key_file_and_forget_takes_a_feeds_name) {
    Fixture f("feed-keys");
    if (!f.ok) return;
    const jage::core::Command* exp = jage::core::find_command("export");
    JAGE_CHECK(exp != nullptr);
    if (exp == nullptr) return;
    const auto run = [&](std::vector<std::string> args) {
        std::vector<std::string_view> v(args.begin(), args.end());
        return jage::core::run_command(*exp, v);
    };
    const std::string home = p::join(f.dir, "home");
    const EnvVar env_home("JAGE_EXPORT_HOME", home);
    std::string error;
    // the vendor's key kept by an install, then the vendor signs with a new one: the class asks for its new key file, never fails the whole listing
    b::ExportInstallOptions io;
    io.from = f.ven_feed;
    io.platform = "vat";
    io.key_file = f.key_file;
    b::InstalledExport x;
    const bool installed = b::install_export(io, x, error);
    JAGE_CHECK(installed);
    if (!installed) return;
    const std::string rotated_seed = jage::core::sha256(std::string_view("acme's second key")).hex(), rotated = p::join(f.dir, "feeds/acme-rotated");
    b::ExportPackResult repacked;
    if (!pack(make_runtime(p::join(f.dir, "rt/vat2"), "vat"), rotated, "nda:acme", rotated_seed, repacked)) return;
    b::FeedSource src;
    JAGE_CHECK(b::resolve_feed(home, rotated, {}, {}, src, error));
    std::vector<b::PlatformState> rows;
    std::vector<std::string> problems;
    JAGE_CHECK(b::platform_states(home, {src}, {}, rows, problems, error));
    JAGE_CHECK(std::any_of(rows.begin(), rows.end(), [](const b::PlatformState& r) { return r.state == "needs-key" && r.access == "nda:acme" && r.platform.empty(); }));
    // an install from it refuses and is not handed to the next feed, and a failed install puts the earlier kept key back
    bool passed_over = true;
    JAGE_CHECK(!b::install_export_from_feed(home, src, "vat", {}, x, error, &passed_over) && !passed_over && has(error, "new key"));
    const std::string kept_key = p::join(home, "keys/acme.json");
    const std::string before = read(kept_key);
    const std::string rotated_file = vendor_key_file(p::join(f.dir, "acme-rotated-first.json"), rotated_seed);
    // the extraction made to fail by a file where the commit folder goes, which no permission bit or privilege gets past
    const std::string commit = p::join(home, b::engine_commit_name()), aside = commit + ".aside";
    JAGE_CHECK(p::rename(commit, aside) && p::write_text(commit, "a file where the commit folder goes"));
    JAGE_CHECK(!b::install_export_from_feed(home, src, "vat", std::vector<std::string>{rotated_file}, x, error) && has(error, "cannot write") && read(kept_key) == before);
    JAGE_CHECK(p::remove_file(commit) && p::rename(aside, commit));
    // two vendors' key files at once, each used for its own class whatever their order
    const std::string other_seed = jage::core::sha256(std::string_view("the invented vendor brine's key")).hex(), brine = p::join(f.dir, "feeds/brine");
    if (!pack(make_runtime(p::join(f.dir, "rt/crate-brine"), "crate"), brine, "nda:brine", other_seed, repacked)) return;
    const std::string brine_key = vendor_key_file(p::join(f.dir, "brine-key.json"), other_seed, "nda:brine");
    const std::string rotated_key = vendor_key_file(p::join(f.dir, "acme-rotated-key.json"), rotated_seed);
    JAGE_CHECK(run({"feeds", "add", "acme", rotated}) == 0 && run({"feeds", "add", "brine", brine}) == 0);
    JAGE_CHECK(run({"install", "vat", "--key-file", rotated_key, "--key-file", brine_key}) == 0);
    JAGE_CHECK(run({"install", "crate", "--from", "brine", "--key-file", rotated_key, "--key-file", brine_key}) == 0);
    // what is installed and what this engine knows, no feed read: a configured feed service that answers nothing is not asked
    const std::string silent_token = p::join(f.dir, "silent.token");
    JAGE_CHECK(write_private(silent_token, "fixture-token\n") && run({"feeds", "add", "silent", "http://127.0.0.1:9", "--token-file", silent_token}) == 0);
    const auto answer = [&](std::vector<std::string> args, int& code) {
        StdoutFile out(p::join(f.dir, "available.json"));
        code = run(std::move(args));
        jage::core::json::Value v;
        jage::core::json::ParseError pe;
        return jage::core::json::parse(out.text(), v, pe) ? v : jage::core::json::Value();
    };
    int code = -1;
    const jage::core::json::Value local = answer({"available", "--local", "--json"}, code);
    const auto state_of = [](const jage::core::json::Value& v, std::string_view platform) {
        if (const jage::core::json::Value* rows = v.find("platforms"))
            for (const jage::core::json::Value& r : rows->as_array())
                if (r.find("platform")->as_string() == platform) return r.find("state")->as_string();
        return std::string("not listed");
    };
    JAGE_CHECK(code == 0 && local.find("problems") != nullptr && local.find("problems")->as_array().empty());
    JAGE_CHECK(state_of(local, "vat") == "installed" && state_of(local, "crate") == "installed");
    const jage::core::json::Value fed = answer({"available", "--json"}, code);
    JAGE_CHECK(code == 0 && fed.find("problems") != nullptr && has(jage::core::json::write(*fed.find("problems")), "feed silent"));
    JAGE_CHECK(run({"feeds", "remove", "silent"}) == 0);
    JAGE_CHECK(run({"available", "--local"}) == 0);
    // forget takes a configured feed's name, and a location nothing is remembered for is an error
    const std::string seen = p::join(home, "feeds-seen.json");
    JAGE_CHECK(has(read(seen), "feeds/acme-rotated"));
    JAGE_CHECK(run({"feeds", "forget", "acme"}) == 0 && !has(read(seen), "feeds/acme-rotated"));
    JAGE_CHECK(run({"feeds", "forget", "acme"}) == 1 && run({"feeds", "forget", p::join(f.dir, "feeds/nowhere")}) == 1);
}

JAGE_TEST(feed, an_access_file_names_its_service_and_is_refused_wider_than_its_owner_expired_or_for_another_feed) {
    Fixture f("feed-access");
    if (!f.ok) return;
    f.now = wall_seconds();
    const jage::core::Command* server = jage::core::find_command("feed-server");
    const jage::core::Command* exp = jage::core::find_command("export");
    JAGE_CHECK(server != nullptr && exp != nullptr);
    if (server == nullptr || exp == nullptr) return;
    const auto run = [](const jage::core::Command& c, std::vector<std::string> args) {
        std::vector<std::string_view> v(args.begin(), args.end());
        return jage::core::run_command(c, v);
    };
    b::FeedService service;
    std::string error;
    const bool started = service.start(f.config(), "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    std::atomic<bool> stop{false};
    jage::test::Thread thread([&] { service.serve(stop); });
    const std::string url = "http://127.0.0.1:" + std::to_string(service.port());
    const std::string access = p::join(f.dir, "pub.jageaccess"), pin(64, 'a');
    // the operator writes the address, the token, the pin and the expiry into one file of the holder's own; a pin alone is a usage error
    JAGE_CHECK(run(*server, {"account", "token", "pub", "--state", f.state, "--by", "operator-a", "--out", access, "--pin", pin}) == 2 && !p::exists(access));
    std::string printed, errors;
    {
        StdoutFile out(p::join(f.dir, "token.out"));
        JAGE_CHECK(run(*server, {"account", "token", "pub", "--state", f.state, "--by", "operator-a", "--out", access, "--feed-url", url, "--json"}) == 0 && owner_only(access));
        const std::string answer = out.text();
        printed += answer;
        // --json: one JSON value and nothing else
        jage::core::json::Value v;
        jage::core::json::ParseError perr;
        JAGE_CHECK(jage::core::json::parse(answer, v, perr) && v.type() == jage::core::json::Type::Object && v.find("account") != nullptr && v.find("account")->as_string() == "pub" &&
                   v.find("kind") != nullptr && v.find("kind")->as_string() == "access" && v.find("file") != nullptr && v.find("expires") != nullptr);
    }
    b::FeedAccess a;
    JAGE_CHECK(b::read_feed_access(access, a, error) && a.feed == url && a.account == "pub" && a.token.size() == 64 && a.pin.empty() && a.expires > wall_seconds());
    JAGE_CHECK(!has(read(p::join(f.state, "audit.jsonl")), a.token));
    // added as a feed by name and read in place at each use: the feed list names the file and holds no token
    const std::string home = p::join(f.dir, "home");
    const EnvVar env("JAGE_EXPORT_HOME", home);
    std::vector<b::FeedSource> sources;
    {
        StdoutFile out(p::join(f.dir, "add.out"));
        JAGE_CHECK(run(*exp, {"feeds", "add", "studio", "--access-file", access, "--pin", pin}) == 2);
        JAGE_CHECK(run(*exp, {"feeds", "add", "studio", "--access-file", access}) == 0);
        JAGE_CHECK(b::read_feed_sources({}, sources, error));
        JAGE_CHECK(run(*exp, {"install", "crate", "--from", "studio"}) == 0);
        printed += out.text();
    }
    JAGE_CHECK(sources.size() == 1 && sources[0].name == "studio" && sources[0].location == url && sources[0].token_file == p::normalize(p::canonical_path(access)) && sources[0].pin.empty());
    JAGE_CHECK(!has(read(p::join(home, "feeds.json")), a.token));
    // the same file wherever a token file is taken, and for another feed refused before its token is sent
    b::FeedSource src;
    b::FeedView view;
    JAGE_CHECK(b::resolve_feed(home, url, access, {}, src, error) && b::read_feed_view(home, src, {}, view, error) && view.account == "pub");
    const std::string other = "http://127.0.0.1:" + std::to_string(service.port() == 65535 ? 65534 : service.port() + 1);
    JAGE_CHECK(b::resolve_feed(home, other, access, {}, src, error) && !b::read_feed_view(home, src, {}, view, error) && has(error, "is for the feed " + url + ", not " + other));
    errors += error;
    // a --pin that differs from the file's own pin is refused before anything is sent
    const std::string pinned = p::join(f.dir, "pinned.jageaccess");
    JAGE_CHECK(write_private(pinned, b::write_feed_access(b::FeedAccess{url, a.token, pin, "pub", wall_seconds() + 3600})));
    JAGE_CHECK(b::resolve_feed(home, url, pinned, std::string(64, 'b'), src, error) && !b::read_feed_view(home, src, {}, view, error) && has(error, "differs from the pin of the access file"));
    errors += error;
    // an address too long for the 1 KiB file is a usage error before a token is issued: the file in use keeps working
    JAGE_CHECK(run(*server, {"account", "token", "pub", "--state", f.state, "--by", "operator-a", "--out", p::join(f.dir, "long.jageaccess"), "--feed-url", url + "/" + std::string(1100, 'x')}) == 2);
    JAGE_CHECK(!p::exists(p::join(f.dir, "long.jageaccess")) && b::resolve_feed(home, url, access, {}, src, error) && b::read_feed_view(home, src, {}, view, error));
    // an expired file names its account and the day
    const std::string old_file = p::join(f.dir, "old.jageaccess");
    JAGE_CHECK(write_private(old_file, b::write_feed_access(b::FeedAccess{url, f.pub_token, {}, "pub", 1000})));
    JAGE_CHECK(b::resolve_feed(home, url, old_file, {}, src, error) && !b::read_feed_view(home, src, {}, view, error) && has(error, "of pub expired on 1970-01-01"));
    // a copy others may read (a file saved from a mail inherits its folder's access) is refused with the command that fixes it; added as a feed it is narrowed first
    const std::string wide = p::join(f.dir, "wide.jageaccess");
    JAGE_CHECK(p::write_text(wide, read(access)));
#if defined(_WIN32)
    const std::string sid = "*" + p::process_user_sid(), quoted = "icacls \"" + wide + "\" ";
    const std::string remedy = quoted + "/reset, then " + quoted + "/inheritance:r /grant:r \"" + sid + ":F\", then " + quoted + "/setowner \"" + sid + "\"";
#else
    JAGE_CHECK(::chmod(wide.c_str(), 0644) == 0);
    const std::string remedy = "chmod 600 \"" + wide + "\"";
#endif
    JAGE_CHECK(!p::is_owner_only(wide) && b::resolve_feed(home, url, wide, {}, src, error) && !b::read_feed_view(home, src, {}, view, error) && has(error, "may be read by others than its owner") &&
               has(error, remedy));
    errors += error;
    JAGE_CHECK(b::feed_source_from_access(wide, "wide", src, error) && p::is_owner_only(wide) && b::read_feed_view(home, src, {}, view, error) && view.account == "pub");
#if !defined(_WIN32)
    // a link is never followed or narrowed: the file itself is named
    const std::string link = p::join(f.dir, "link.jageaccess");
    JAGE_CHECK(::symlink(access.c_str(), link.c_str()) == 0);
    JAGE_CHECK(!b::feed_source_from_access(link, "link", src, error) && has(error, "is a link: name the file itself"));
    errors += error;
    JAGE_CHECK(b::resolve_feed(home, url, link, {}, src, error) && !b::read_feed_view(home, src, {}, view, error) && has(error, "is a link: name the file itself"));
#endif
    // the token appears in nothing printed and in no refusal
    JAGE_CHECK(!printed.empty() && !has(printed, a.token) && !has(errors + error, a.token));
    stop = true;
    thread.join();
}

// A plain token file holds the same token as an access file: one its owner alone may read is read, a wider one is refused naming it and the fix.
JAGE_TEST(feed, a_plain_token_file_others_may_read_is_refused_with_the_command_that_fixes_it) {
    const jage::test::TempDir dir("feed-plain-token");
    const std::string token(64, 'e'), own = p::join(dir.path(), "own.token"), wide = p::join(dir.path(), "wide.token");
    JAGE_CHECK(write_private(own, token + "\n"));
    b::FeedSource src{"studio", "https://feed.example.com", own, {}};
    std::string read, pin, error;
    JAGE_CHECK(b::read_feed_token(src, 2000000000, read, pin, nullptr, error) && read == token && pin.empty());
    JAGE_CHECK(p::write_text(wide, token + "\n"));
#if defined(_WIN32)
    const std::string sid = "*" + p::process_user_sid(), quoted = "icacls \"" + wide + "\" ";
    const std::string remedy = quoted + "/reset, then " + quoted + "/inheritance:r /grant:r \"" + sid + ":F\", then " + quoted + "/setowner \"" + sid + "\"";
#else
    const std::string remedy = "chmod 600 \"" + wide + "\"";
#endif
    src.token_file = wide;
#if defined(_WIN32)
    const std::vector<int> modes{0};
#else
    const std::vector<int> modes{0640, 0604};
#endif
    for (const int mode : modes) {
#if defined(_WIN32)
        (void)mode;
#else
        JAGE_CHECK(::chmod(wide.c_str(), static_cast<mode_t>(mode)) == 0);
#endif
        read.clear();
        JAGE_CHECK(!p::is_owner_only(wide) && !b::read_feed_token(src, 2000000000, read, pin, nullptr, error) && read.empty());
        JAGE_CHECK(has(error, "the token file " + wide + " may be read by others than its owner") && has(error, remedy) && !has(error, token) && b::feed_token_remedy(wide) == remedy);
    }
    JAGE_CHECK(b::feed_token_remedy(own).empty());
#if defined(_WIN32)
    // an explicit entry for Users stays after the second command alone: the printed commands, run as printed and in their order, make the file
    // the user's alone, in this session and in a standard one, where a file Administrators own (an elevated process's) is refused
    std::string root;
    JAGE_CHECK(p::get_env("SystemRoot", root));
    const std::string icacls = p::join(root, "System32/icacls.exe");
    const std::string_view grant[] = {wide, "/grant", "*S-1-5-32-545:R"};
    p::ProcessResult ran;
    JAGE_CHECK(jage::test::run_process(icacls, grant, ran) && !p::is_owner_only(wide));
    const std::string printed = b::feed_token_remedy(wide);
    JAGE_CHECK(printed == remedy);
    std::size_t commands = 0;
    for (std::size_t at = 0; at < printed.size(); ++commands) {
        const std::size_t then = printed.find(", then ", at);
        const std::string command = printed.substr(at, (then == std::string::npos ? printed.size() : then) - at);
        at = then == std::string::npos ? printed.size() : then + 7;
        std::vector<std::string> words;
        for (std::size_t k = command.find(' ') + 1; k < command.size();) {
            const bool in_quotes = command[k] == '"';
            const std::size_t end = in_quotes ? command.find('"', k + 1) : command.find(' ', k);
            words.push_back(command.substr(in_quotes ? k + 1 : k, (end == std::string::npos ? command.size() : end) - (in_quotes ? k + 1 : k)));
            k = end == std::string::npos ? command.size() : end + (in_quotes ? 2 : 1);
        }
        const std::vector<std::string_view> args(words.begin(), words.end());
        JAGE_CHECK(command.starts_with("icacls ") && jage::test::run_process(icacls, args, ran));
    }
    bool standard = false;
    JAGE_CHECK(commands == 3 && p::is_owner_only(wide) && jage::test::as_standard_session([&] { standard = p::is_owner_only(wide); }) && standard);
#endif
    // a folder (and on POSIX a pipe) is no file a token is read from, and says so rather than naming the permissions
    src.token_file = dir.path();
    JAGE_CHECK(!b::read_feed_token(src, 2000000000, read, pin, nullptr, error) && has(error, " is no regular file") && b::feed_token_remedy(dir.path()).empty());
    if (p::fifos_available()) {
        const std::string pipe = p::join(dir.path(), "pipe.token");
        JAGE_CHECK(p::make_fifo(pipe));
        src.token_file = pipe;
        JAGE_CHECK(!b::read_feed_token(src, 2000000000, read, pin, nullptr, error) && has(error, "the token file " + pipe + " is no regular file") && !has(error, "chmod"));
    } else {
        std::printf("    the platform has no named pipes (platform::fifos_available): the pipe case is skipped\n");
    }
}

// An archive is served whole or by one range under its index's SHA-256 as ETag; another version's If-Range gets the whole file.
JAGE_TEST(feed, an_archive_is_served_by_range_under_its_etag_and_a_changed_version_is_sent_whole) {
    Fixture f("feed-range");
    if (!f.ok) return;
    b::FeedService service;
    std::string error;
    JAGE_CHECK(service.start(f.config(), "127.0.0.1", 0, error));
    const std::string path = "/v1/packages/public/" + std::string(p::file_name(f.crate_pkg.archive)), etag = "\"" + f.crate_pkg.sha256 + "\"";
    std::vector<std::uint8_t> whole;
    JAGE_CHECK(p::read_file(f.crate_pkg.archive, whole) && whole.size() > 100);
    if (whole.size() <= 100) return;
    const std::size_t size = whole.size();
    const auto ask = [&](std::vector<http::Header> headers) {
        http::Request r = get(path, f.pub_token);
        for (http::Header& h : headers) r.headers.push_back(std::move(h));
        http::Response res;
        service.answer(r, res);
        return res;
    };
    const auto header = [](const http::Response& r, std::string_view name) {
        for (const http::Header& h : r.headers) if (h.name == name) return h.value;
        return std::string();
    };
    const auto bytes = [&](std::size_t from, std::size_t to) { return std::vector<std::uint8_t>(whole.begin() + static_cast<std::ptrdiff_t>(from), whole.begin() + static_cast<std::ptrdiff_t>(to + 1)); };
    http::Response r = ask({});
    JAGE_CHECK(r.status == 200 && r.body == whole && header(r, "ETag") == etag && header(r, "Accept-Ranges") == "bytes" && header(r, "Content-Range").empty());
    r = ask({{"range", "bytes=10-19"}});
    JAGE_CHECK(r.status == 206 && r.body == bytes(10, 19) && header(r, "Content-Range") == "bytes 10-19/" + std::to_string(size) && header(r, "ETag") == etag);
    r = ask({{"range", "bytes=40-"}, {"if-range", etag}});
    JAGE_CHECK(r.status == 206 && r.body == bytes(40, size - 1) && header(r, "Content-Range") == "bytes 40-" + std::to_string(size - 1) + "/" + std::to_string(size));
    r = ask({{"range", "bytes=-7"}});
    JAGE_CHECK(r.status == 206 && r.body == bytes(size - 7, size - 1));
    r = ask({{"range", "bytes=5-" + std::to_string(size + 50)}});
    JAGE_CHECK(r.status == 206 && r.body == bytes(5, size - 1));
    for (const std::string& range : {"bytes=" + std::to_string(size) + "-", std::string("bytes=-0"), "bytes=" + std::to_string(size + 9) + "-" + std::to_string(size + 20)}) {
        r = ask({{"range", range}});
        JAGE_CHECK(r.status == 416 && header(r, "Content-Range") == "bytes */" + std::to_string(size) && body(r).find("range not satisfiable") != std::string::npos);
    }
    // the resume of another version, a set of ranges and a form the service does not take: the whole file
    const std::vector<std::vector<http::Header>> whole_asks{{{"range", "bytes=40-"}, {"if-range", "\"" + std::string(64, '0') + "\""}}, {{"range", "bytes=40-"}, {"if-range", "W/" + etag}},
                                                            {{"range", "bytes=0-1,5-9"}}, {{"range", "items=0-9"}}, {{"range", "bytes=9-3"}}, {{"range", "bytes= 10-19"}},
                                                            {{"range", "bytes=1234567890123456789-"}}};
    for (const std::vector<http::Header>& h : whole_asks) {
        r = ask(h);
        JAGE_CHECK(r.status == 200 && r.body == whole && header(r, "Content-Range").empty());
    }
    const std::string audit = read(p::join(f.state, "audit.jsonl"));
    JAGE_CHECK(has(audit, "\"range\":\"10-19\"") && has(audit, "\"reason\":\"range\""));
    // an index whose SHA-256 is no hex (the service does not verify signatures) gives no ETag, and no byte of it reaches a header
    const std::string index_file = p::join(f.pub_feed, "index.json");
    std::string index = read(index_file);
    const std::size_t at = index.find(f.crate_pkg.sha256);
    JAGE_CHECK(at != std::string::npos);
    if (at == std::string::npos) return;
    JAGE_CHECK(p::write_text(index_file, index.replace(at, f.crate_pkg.sha256.size(), "x\\r\\nX-Evil: 1\\r\\n\\\"")));
    r = ask({{"range", "bytes=10-19"}});
    JAGE_CHECK(r.status == 206 && r.body == bytes(10, 19) && header(r, "ETag").empty() && header(r, "X-Evil").empty());
    for (const http::Header& h : r.headers) JAGE_CHECK(h.value.find_first_of("\r\n") == std::string::npos && h.name.find("Evil") == std::string::npos);
    r = ask({{"range", "bytes=10-19"}, {"if-range", "\"x\""}});
    JAGE_CHECK(r.status == 200 && r.body == whole);
}

JAGE_TEST(feed, a_version_two_feeds_give_to_two_engines_installs_neither) {
    Fixture f("feed-version");
    if (!f.ok) return;
    const EnvVar own_home("JAGE_EXPORT_HOME", p::join(f.dir, "home-version"));
    std::string error;
    for (const auto& [name, commit] : {std::pair<std::string, std::string>("one", "0a0a0a0a0a0a"), std::pair<std::string, std::string>("two", "a1a1a1a1a1a1")}) {
        b::EnginePackOptions ep;
        ep.root = make_standin(p::join(f.dir, "engines/" + commit), commit, "mode=contract\n", "7.1.0");
        ep.feed = p::join(f.dir, "feed-" + name);
        ep.signing_key = dev_seed("public");
        b::ExportPackResult r;
        JAGE_CHECK(b::pack_engine(ep, r, error) && b::add_feed_source({}, b::FeedSource{name, ep.feed, {}, {}}, error));
    }
    b::EngineInstallOptions io;
    b::InstalledEngine x;
    io.version = "7.1.0";
    JAGE_CHECK(!b::install_engine_from_feeds({}, io, x, error) && has(error, "0a0a0a0a0a0a of the feed one and a1a1a1a1a1a1 of the feed two") && has(error, "name one by --commit"));
    io.version.clear();
    io.commit = "a1a1a1a1a1a1";
    JAGE_CHECK(b::install_engine_from_feeds({}, io, x, error) && x.manifest.engine_commit == "a1a1a1a1a1a1");
}

JAGE_TEST(feed, an_update_takes_the_newest_engine_lets_it_install_the_export_packages_and_switches_only_when_all_succeed) {
    Fixture f("feed-update");
    if (!f.ok) return;
    b::FeedService service;
    std::string error;
    const bool started = service.start(f.config(), "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    std::atomic<bool> stop{false};
    jage::test::Thread thread([&] { service.serve(stop); });
    const std::string url = "http://127.0.0.1:" + std::to_string(service.port());
    const std::string home = p::join(f.dir, "home"), log = p::join(f.dir, "standin.log"), access = p::join(f.dir, "pub.jageaccess");
    JAGE_CHECK(write_private(access, b::write_feed_access(b::FeedAccess{url, f.pub_token, {}, "pub", wall_seconds() + 86400})));
    b::FeedSource pub;
    JAGE_CHECK(b::feed_source_from_access(access, {}, pub, error) && pub.name == "pub" && pub.location == url);
    // published in this order, so the feed's sequence names the newest
    const auto publish = [&](const std::string& commit, const std::string& cfg, const std::string& version = b::engine_version_name()) {
        b::EnginePackOptions ep;
        ep.root = make_standin(p::join(f.dir, "engines/" + commit), commit, cfg, version);
        ep.feed = f.pub_feed;
        ep.signing_key = dev_seed("public");
        b::ExportPackResult r;
        std::string why;
        const bool packed = b::pack_engine(ep, r, why);
        if (!packed) std::printf("    %s\n", why.c_str());
        JAGE_CHECK(packed);
    };
    const auto folder_of = [&](const std::string& commit) { return p::join(p::join(home, commit), std::string(b::kEngineFolder)); };
    const auto current = [&] { return current_engine(home); };
    publish("0a0a0a0a0a0a", "mode=contract\n");
    publish("a1a1a1a1a1a1", "mode=contract\n");
    b::InstalledEngine x;
    for (const char* commit : {"0a0a0a0a0a0a", "a1a1a1a1a1a1"}) {
        b::EngineInstallOptions io;
        io.commit = commit;
        JAGE_CHECK(b::install_engine_from_feed(home, pub, io, x, error));
    }
    JAGE_CHECK(b::use_engine(home, "a1a1a1a1a1a1", x, error) && p::create_directories(p::join(home, "a1a1a1a1a1a1/crate")));
    b::EngineUpdateOptions uo;
    uo.home = home;
    uo.sources = {pub};
    b::EngineUpdateResult res;

    // an engine that does not start stays installed, the current one stays current; its output comes apart from the sentence
    publish("d4d4d4d4d4d4", "mode=dead\n");
    const bool dead_refused = !b::update_engine(uo, res, error) && has(error, "does not start on this system (exit code 3)");
    if (!dead_refused) std::printf("    update_engine: %s; current %s\n", error.c_str(), current().c_str());
    JAGE_CHECK(dead_refused && current() == p::resolved_path(folder_of("a1a1a1a1a1a1")));
    JAGE_CHECK(p::exists(folder_of("d4d4d4d4d4d4")) && has(res.output, "stand-in that does not start") && !has(error, "stand-in that does not start"));
    // one from before the tool contract (contract a usage error, jage version answered) is refused and its fresh install removed
    publish("0d0d0d0d0d0d", "mode=old\n");
    const bool old_taken = b::update_engine(uo, res, error);
    if (old_taken) std::printf("    update_engine took the engine from before the tool contract; current %s\n", current().c_str());
    JAGE_CHECK(!old_taken);
    const bool old_named = has(error, "was made before the tool contract");
    if (!old_named) std::printf("    update_engine: %s; output %s\n", error.c_str(), res.output.c_str());
    JAGE_CHECK(old_named);
    const std::string old_folder = folder_of("0d0d0d0d0d0d");
    const bool old_left = p::exists(old_folder);
    if (old_left) {
        // the rename remove_engine starts with, tried again for its Windows error, then the removal, so the later checks see the update's state
        std::string why;
        const std::string aside = old_folder + ".probe";
        const bool moved = p::rename(old_folder, aside, &why);
        if (moved) std::printf("    the refused engine's folder stayed, and moves now\n");
        else std::printf("    the refused engine's folder stayed: %s\n", why.c_str());
        if (moved && !p::rename(aside, old_folder)) std::printf("    the folder did not move back from %s\n", aside.c_str());
        bool was_current = false;
        if (!b::remove_engine(home, "0d0d0d0d0d0d", was_current, why)) std::printf("    remove_engine: %s\n", why.c_str());
    }
    JAGE_CHECK(!old_left);
    // one whose jage answers the contract as another commit is not the engine its package installed
    publish("c3c3c3c3c3c3", "mode=contract\nanswer_commit=ffffffffffff\n");
    JAGE_CHECK(!b::update_engine(uo, res, error) && has(error, "answers the tool contract as commit ffffffffffff") && current() == p::resolved_path(folder_of("a1a1a1a1a1a1")));
    // an export package the new engine cannot install: its reason named, nothing switched
    publish("f5f5f5f5f5f5", "mode=contract\navailable=crate\nfail=crate\nwhy=the feed holds no crate package for this engine\n");
    JAGE_CHECK(!b::update_engine(uo, res, error) && has(error, "could not install the export package of crate: the feed holds no crate package for this engine;") && has(error, "stays current"));
    JAGE_CHECK(current() == p::resolved_path(folder_of("a1a1a1a1a1a1")));

    // the newest: checked, its export packages installed by its own jage with the home and batch mode, then current; all but the newest two removed
    publish("b2b2b2b2b2b2", "mode=contract\navailable=crate\nlog=" + log + "\n");
    JAGE_CHECK(b::update_engine(uo, res, error) && res.updated && res.previous == "a1a1a1a1a1a1" && res.engine.manifest.engine_commit == "b2b2b2b2b2b2" && res.feed == "pub");
    JAGE_CHECK(res.platforms.size() == 1 && res.platforms[0].platform == "crate" && res.platforms[0].state == "installed" && p::exists(p::join(home, "b2b2b2b2b2b2/crate/runtime.json")));
    JAGE_CHECK(current() == p::resolved_path(folder_of("b2b2b2b2b2b2")) && p::exists(folder_of("a1a1a1a1a1a1")));
    std::vector<std::string> removed = res.removed;
    std::sort(removed.begin(), removed.end());
    JAGE_CHECK((removed == std::vector<std::string>{"0a0a0a0a0a0a", "c3c3c3c3c3c3", "d4d4d4d4d4d4", "f5f5f5f5f5f5"}));
    const std::string calls = read(log);
    JAGE_CHECK(has(calls, "export install crate --from " + url + " --token-file " + pub.token_file + " --json | home=" + p::normalize(home) + " batch=1"));
    JAGE_CHECK(has(calls, "export available --from " + url) && !has(calls, f.pub_token));
    // nothing newer: nothing changes
    JAGE_CHECK(b::update_engine(uo, res, error) && !res.updated && res.removed.empty() && current() == p::resolved_path(folder_of("b2b2b2b2b2b2")));
    // a lower version published after it has the higher sequence and is still not newer
    publish("e0e0e0e0e0e0", "mode=contract\n", "0.0.1");
    JAGE_CHECK(b::update_engine(uo, res, error) && !res.updated && current() == p::resolved_path(folder_of("b2b2b2b2b2b2")) && !p::exists(folder_of("e0e0e0e0e0e0")));
    stop = true;
    thread.join();
}

// An update reports the download, each export package with its new engine's own records, and the switch; a sink that says stop keeps the current engine.
JAGE_TEST(feed, an_update_reports_its_steps_and_a_sink_that_stops_it_keeps_the_current_engine) {
    Fixture f("feed-update-steps");
    if (!f.ok) return;
    b::FeedService service;
    std::string error;
    const bool started = service.start(f.config(), "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    std::atomic<bool> stop{false};
    jage::test::Thread thread([&] { service.serve(stop); });
    const std::string url = "http://127.0.0.1:" + std::to_string(service.port());
    const std::string home = p::join(f.dir, "home"), access = p::join(f.dir, "pub.jageaccess"), held = p::join(f.dir, "held");
    JAGE_CHECK(write_private(access, b::write_feed_access(b::FeedAccess{url, f.pub_token, {}, "pub", wall_seconds() + 86400})));
    b::FeedSource pub;
    JAGE_CHECK(b::feed_source_from_access(access, {}, pub, error));
    const auto publish = [&](const std::string& commit, const std::string& cfg) {
        b::EnginePackOptions ep;
        ep.root = make_standin(p::join(f.dir, "engines/" + commit), commit, cfg);
        ep.feed = f.pub_feed;
        ep.signing_key = dev_seed("public");
        b::ExportPackResult r;
        std::string why;
        JAGE_CHECK(b::pack_engine(ep, r, why));
    };
    const auto current = [&] { return current_engine(home); };
    publish("a1a1a1a1a1a1", "mode=contract\n");
    b::InstalledEngine x;
    b::EngineInstallOptions io;
    io.commit = "a1a1a1a1a1a1";
    JAGE_CHECK(b::install_engine_from_feed(home, pub, io, x, error) && b::use_engine(home, "a1a1a1a1a1a1", x, error) && p::create_directories(p::join(home, "a1a1a1a1a1a1/crate")));
    const std::string first = current();
    struct Steps final : b::ProgressSink {
        std::vector<std::string> seen;
        std::string stop_at;
        bool report(std::string_view step, std::uint64_t done, std::uint64_t total) override {
            seen.push_back(std::string(step) + " " + std::to_string(done) + "/" + std::to_string(total));
            return stop_at.empty() || step.find(stop_at) == std::string_view::npos;
        }
        bool saw(std::string_view what) const { return std::any_of(seen.begin(), seen.end(), [&](const std::string& s) { return s == what; }); }
    };
    b::EngineUpdateOptions uo;
    uo.home = home;
    uo.sources = {pub};
    b::EngineUpdateResult res;
    // a new engine that refuses crate in its last record: its sentence is the reason, nothing switched
    publish("c3c3c3c3c3c3", "mode=contract\navailable=crate\nprogress=1\nfail=crate\nwhy=the feed holds no crate package for this engine\n");
    Steps refused;
    uo.progress = &refused;
    const bool crate_refused = !b::update_engine(uo, res, error) && has(error, "could not install the export package of crate: the feed holds no crate package for this engine;");
    if (!crate_refused) std::printf("    update_engine: %s; current %s\n", error.c_str(), current().c_str());
    JAGE_CHECK(crate_refused && current() == first);
    JAGE_CHECK(refused.saw("export package crate: download crate 1/3"));
    // the newest installs crate with its step records; its download step waits until the file `held` exists
    publish("b2b2b2b2b2b2", "mode=contract\navailable=crate\nprogress=1\nheld=" + held + "\n");
    // stopped in the new engine's own download step: its child ends, nothing is switched
    Steps in_child;
    in_child.stop_at = "export package crate: download";
    uo.progress = &in_child;
    JAGE_CHECK(!b::update_engine(uo, res, error) && error == b::kProgressStopped && current() == first);
    JAGE_CHECK(in_child.saw("export package crate 0/1") && in_child.saw("export package crate: download crate 1/3") && !p::exists(p::join(home, "b2b2b2b2b2b2/crate")));
    JAGE_CHECK(std::any_of(in_child.seen.begin(), in_child.seen.end(), [](const std::string& step) { return step.starts_with("verify "); }));
    // stopped at the switch: the export package is installed, the current engine stays
    JAGE_CHECK(p::write_text(held, "go"));
    Steps at_switch;
    at_switch.stop_at = "switch";
    uo.progress = &at_switch;
    JAGE_CHECK(!b::update_engine(uo, res, error) && error == b::kProgressStopped && current() == first);
    JAGE_CHECK(at_switch.saw("check engine b2b2b2b2b2b2 0/0") && at_switch.saw("export package crate: unpack crate 3/3") && at_switch.saw("switch to engine b2b2b2b2b2b2 1/1"));
    // jage engine update --progress reads it to the end: its step records, then the --json object as the last record's result, and the switch
    const jage::core::Command* engine = jage::core::find_command("engine");
    JAGE_CHECK(engine != nullptr);
    if (engine == nullptr) return;
    std::string text;
    int code = -1;
    {
        const EnvVar env_home("JAGE_EXPORT_HOME", home);
        StdoutFile out(p::join(f.dir, "update.records"));
        const std::vector<std::string_view> args{"update", "--from", url, "--token-file", pub.token_file, "--progress"};
        code = jage::core::run_command(*engine, args);
        text = out.text();
    }
    JAGE_CHECK(code == 0 && has(text, R"({"progress":{"step":"check engine b2b2b2b2b2b2","done":0,"total":0}})") && has(text, R"("step":"switch to engine b2b2b2b2b2b2")"));
    std::string last = text;
    while (!last.empty() && (last.back() == '\n' || last.back() == '\r')) last.pop_back();
    last = last.substr(last.rfind('\n') == std::string::npos ? 0 : last.rfind('\n') + 1);
    jage::core::json::Value answer;
    jage::core::json::ParseError pe;
    const bool parsed = jage::core::json::parse(last, answer, pe);
    const jage::core::json::Value* result = parsed ? answer.find("result") : nullptr;
    JAGE_CHECK(parsed && answer.find("ok") != nullptr && answer.find("ok")->as_bool() && result != nullptr && result->find("updated") != nullptr && result->find("updated")->as_bool());
    JAGE_CHECK(current() != first);
    stop = true;
    thread.join();
}

JAGE_TEST(feed, an_update_run_by_the_engine_it_replaces_keeps_that_engine_whatever_keep_says) {
    Fixture f("feed-update-self");
    if (!f.ok) return;
    const std::string own = b::engine_commit_name();
    JAGE_CHECK(own != "unknown");
    if (own == "unknown") return;
    b::FeedService service;
    std::string error;
    const bool started = service.start(f.config(), "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    std::atomic<bool> stop{false};
    jage::test::Thread thread([&] { service.serve(stop); });
    const std::string url = "http://127.0.0.1:" + std::to_string(service.port());
    const std::string home = p::join(f.dir, "home"), access = p::join(f.dir, "pub.jageaccess");
    JAGE_CHECK(write_private(access, b::write_feed_access(b::FeedAccess{url, f.pub_token, {}, "pub", wall_seconds() + 86400})));
    b::FeedSource pub;
    JAGE_CHECK(b::feed_source_from_access(access, {}, pub, error));
    const auto publish = [&](const std::string& commit) {
        b::EnginePackOptions ep;
        ep.root = make_standin(p::join(f.dir, "engines/" + commit), commit, "mode=contract\n");
        ep.feed = f.pub_feed;
        ep.signing_key = dev_seed("public");
        b::ExportPackResult r;
        std::string why;
        JAGE_CHECK(b::pack_engine(ep, r, why));
    };
    const auto folder_of = [&](const std::string& commit) { return p::join(p::join(home, commit), std::string(b::kEngineFolder)); };
    // the engine of this build's commit is current; a newer one is published after it
    publish(own);
    b::EngineInstallOptions io;
    io.commit = own;
    b::InstalledEngine x;
    JAGE_CHECK(b::install_engine_from_feed(home, pub, io, x, error) && b::use_engine(home, own, x, error));
    publish("b2b2b2b2b2b2");
    // that engine's own jage, started through current, updates with --keep 1: the switch happens, the engine it runs from stays
    const std::string through = p::join(p::join(home, std::string(b::kEngineCurrent)), std::string(kJageProgram));
    JAGE_CHECK(p::exists(through) && current_engine(home) == p::resolved_path(folder_of(own)));
    const std::string_view args[] = {"update", home, access, "1"};
    p::ProcessResult res;
    JAGE_CHECK(p::run_process(p::ProgramClass::Engine, through, args, res));
    std::printf("    %s", res.stdout_text.c_str());
    JAGE_CHECK(res.exit_code == 0 && has(res.stdout_text, "updated=1") && has(res.stdout_text, "stays: this jage runs from it") && !has(res.stdout_text, "removed=" + own));
    JAGE_CHECK(p::exists(p::join(folder_of(own), std::string(kJageProgram))) && current_engine(home) == p::resolved_path(folder_of("b2b2b2b2b2b2")));
    stop = true;
    thread.join();
}


// Installed engines and launchers take the newest by the index's system and never read the name: an engine with modules is listed under a system of its own.
JAGE_TEST(feed, an_engine_without_modules_never_takes_one_with_them_and_one_with_them_updates_to_the_same_modules_only) {
    Fixture f("feed-engine-modules");
    if (!f.ok) return;
    const std::string feed = p::join(f.dir, "mixed"), home = p::join(f.dir, "home"), system(jage::core::build_platform());
    const std::string plain = "a1a1a1a1a1a1", sea = plain + "-m0123456789ab", land = "c3c3c3c3c3c3-mfedcba987654", newer = "b2b2b2b2b2b2", newer_sea = "d4d4d4d4d4d4-m111122223333";
    std::string error;
    const auto publish = [&](const std::string& commit, const std::string& module, std::uint32_t keep = 0) {
        b::EnginePackOptions ep;
        ep.root = make_standin(p::join(f.dir, "engines/" + commit), commit, "mode=contract\n", b::engine_version_name(), module);
        ep.feed = feed;
        ep.keep = keep;
        ep.signing_key = dev_seed("public");
        b::ExportPackResult r;
        std::string why;
        const bool packed = b::pack_engine(ep, r, why);
        if (!packed) std::printf("    %s\n", why.c_str());
        JAGE_CHECK(packed);
    };
    publish(plain, {});
    publish(sea, "sea");
    // what an engine of today asks an index for, its system and the core of it, names no engine with modules
    b::FeedIndex index;
    JAGE_CHECK(b::read_feed_index(feed, {}, {}, index, error) && !index.packages.empty());
    for (const b::FeedEntry& e : index.packages) {
        const bool with = e.engine_commit == sea;
        JAGE_CHECK(e.platform.starts_with(system + "-modules") == with && e.modules == (with ? std::vector<std::string>{"sea"} : std::vector<std::string>{}));
    }
    // without a commit the newest engine without modules; the shortened commit both begin with is refused, each whole name takes its own
    b::EngineInstallOptions io;
    io.from = feed;
    io.home = home;
    b::InstalledEngine x;
    JAGE_CHECK(b::install_engine(io, x, error) && x.manifest.engine_commit == plain && x.manifest.modules.empty());
    io.commit = plain.substr(0, 8);
    JAGE_CHECK(!b::install_engine(io, x, error) && has(error, "names 2 engines: " + plain + " and " + sea));
    io.commit = sea;
    JAGE_CHECK(b::install_engine(io, x, error) && x.manifest.engine_commit == sea && x.manifest.modules == std::vector<std::string>{"sea"});
    b::EngineUpdateOptions uo;
    uo.home = home;
    uo.sources = {b::FeedSource{"night", feed, {}, {}}};
    b::EngineUpdateResult res;
    const auto stays = [&](const std::string& commit) {
        const bool same = b::use_engine(home, commit, x, error) && b::update_engine(uo, res, error) && !res.updated && current_engine(home) == p::resolved_path(p::join(p::join(home, commit), std::string(b::kEngineFolder)));
        if (!same) std::printf("    %s; current %s\n", error.c_str(), current_engine(home).c_str());
        return same;
    };
    JAGE_CHECK(stays(plain));
    // newer engines without modules and with other ones are none for the engine with sea; a newer one with sea is, and --keep counts each set apart
    publish(newer, {});
    publish(land, "land");
    JAGE_CHECK(stays(sea));
    publish(newer_sea, "sea", 1);
    const bool taken = b::update_engine(uo, res, error) && res.updated && res.engine.manifest.engine_commit == newer_sea;
    if (!taken) std::printf("    update_engine: %s\n", error.c_str());
    JAGE_CHECK(taken);
    const bool released = b::engine_version_name().find('-') == std::string::npos;  // a feed keeps every release, and an engine built on a release tag packs one
    std::vector<std::string> with_modules{land, newer_sea};
    if (released) with_modules.insert(with_modules.begin(), sea);
    JAGE_CHECK(feed_commits(feed, "engine", system) == std::vector<std::string>({plain, newer}) && feed_commits(feed, "engine", system + "-modules") == with_modules);
    // an installed engine without modules reads a stated range and no name, so the export package of an engine with modules states none
    const std::string runtime = make_runtime(p::join(f.dir, "rt-modules"), "crate"), out = p::join(f.dir, "ranged.jageexport");
    std::string json = read(p::join(runtime, "runtime.json"));
    replace(json, b::engine_commit_name(), sea);
    JAGE_CHECK(p::write_text(p::join(runtime, "runtime.json"), json));
    JAGE_CHECK(run_words("export", {"pack", "--runtime", runtime, "--out", out, "--compatible", "0.0.1..999.0.0"}) == 1 && !p::exists(out) && run_words("export", {"pack", "--runtime", runtime, "--out", out}) == 0);
}

JAGE_TEST(feed, two_updates_and_a_prune_keep_every_part_an_installed_engine_needs) {
    namespace j = jage::core::json;
    Fixture f("feed-update-needs");
    if (!f.ok) return;
    b::FeedService service;
    std::string error;
    const bool started = service.start(f.config(), "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    std::atomic<bool> stop{false};
    jage::test::Thread thread([&] { service.serve(stop); });
    const std::string url = "http://127.0.0.1:" + std::to_string(service.port());
    const std::string home = p::join(f.dir, "home"), access = p::join(f.dir, "pub.jageaccess"), tools = b::tool_home(home);
    JAGE_CHECK(write_private(access, b::write_feed_access(b::FeedAccess{url, f.pub_token, {}, "pub", wall_seconds() + 86400})));
    b::FeedSource pub;
    JAGE_CHECK(b::feed_source_from_access(access, {}, pub, error));
    const auto publish = [&](const std::string& commit, const std::string& needs) {
        b::EnginePackOptions ep;
        ep.root = make_standin(p::join(f.dir, "engines/" + commit), commit, "mode=contract\nneeds=" + needs + "\n");
        ep.feed = f.pub_feed;
        ep.signing_key = dev_seed("public");
        b::ExportPackResult r;
        std::string why;
        JAGE_CHECK(b::pack_engine(ep, r, why));
    };
    const auto needs_of = [&](const std::string& commit) { return p::join(tools, "needs/" + commit + ".json"); };
    const auto part = [&](const std::string& folder, const std::string& id, const std::string& version) {
        const std::string dir = p::join(tools, folder);
        JAGE_CHECK(p::create_directories(dir) && p::write_text(p::join(dir, std::string(b::kToolPartFile)),
                                                               j::write(j::Value(j::Object{{"format", j::Value(b::kToolPartFormat)}, {"version", j::Value(std::int64_t{1})}, {"id", j::Value(id)},
                                                                                           {"part_version", j::Value(version)}, {"files", j::Value(1)}, {"bytes", j::Value(1)}}))));
        return dir;
    };
    // engine A installs tool 1.0; updates bring B and C, each pinning its own tool beside the shared kit, and remove A
    publish("a1a1a1a1a1a1", "android:tool:1.0:fx/tool/1.0");
    b::EngineInstallOptions io;
    io.commit = "a1a1a1a1a1a1";
    b::InstalledEngine x;
    JAGE_CHECK(b::install_engine_from_feed(home, pub, io, x, error) && b::use_engine(home, "a1a1a1a1a1a1", x, error));
    b::EngineUpdateOptions uo;
    uo.home = home;
    uo.sources = {pub};
    b::EngineUpdateResult res;
    publish("b2b2b2b2b2b2", "android:tool:2.0:fx/tool/2.0,android:kit:2.1:fx/kit-2.1");
    JAGE_CHECK(b::update_engine(uo, res, error) && res.updated && res.engine.manifest.engine_commit == "b2b2b2b2b2b2");
    publish("c3c3c3c3c3c3", "android:tool:3.0:fx/tool/3.0,android:kit:2.1:fx/kit-2.1");
    JAGE_CHECK(b::update_engine(uo, res, error) && res.updated && res.removed == std::vector<std::string>{"a1a1a1a1a1a1"});
    JAGE_CHECK(p::exists(needs_of("b2b2b2b2b2b2")) && p::exists(needs_of("c3c3c3c3c3c3")));
    const std::string old_tool = part("fx/tool/1.0", "tool", "1.0");
    for (const auto& [folder, version] : {std::pair<std::string, std::string>{"fx/tool/2.0", "2.0"}, {"fx/tool/3.0", "3.0"}}) (void)part(folder, "tool", version);
    (void)part("fx/kit-2.1", "kit", "2.1");
    std::vector<std::string> removed;
    std::uint64_t bytes = 0;
    JAGE_CHECK(b::prune_modules(home, false, removed, bytes, error) && removed == std::vector<std::string>{old_tool});
    for (const char* folder : {"fx/tool/2.0", "fx/tool/3.0", "fx/kit-2.1"}) JAGE_CHECK(p::is_directory(p::join(tools, folder)));
    // without their needs files the installed engines are asked, and their answers written
    JAGE_CHECK(p::remove_file(needs_of("b2b2b2b2b2b2")) && p::remove_file(needs_of("c3c3c3c3c3c3")));
    (void)part("fx/tool/1.0", "tool", "1.0");
    JAGE_CHECK(b::prune_modules(home, false, removed, bytes, error) && removed == std::vector<std::string>{old_tool});
    std::string text;
    JAGE_CHECK(p::read_text(needs_of("b2b2b2b2b2b2"), text) && has(text, "fx/tool/2.0") && p::exists(needs_of("c3c3c3c3c3c3")));
    for (const char* folder : {"fx/tool/2.0", "fx/tool/3.0", "fx/kit-2.1"}) JAGE_CHECK(p::is_directory(p::join(tools, folder)));
    stop = true;
    thread.join();
}

JAGE_TEST(feed, the_signed_tool_listing_keeps_the_version_one_route_and_ranges) {
    Fixture f("feed-tools");
    if (!f.ok) return;
    b::SigningKey key;
    key.seed = jage::core::sha256(std::string_view("fixture listing")).bytes;
    b::FeedServiceConfig config = f.config();
    config.listing_keys.push_back(key.public_hex());
    b::FeedService service;
    std::string error;
    const bool started = service.start(config, "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    http::Response r;
    // no listing yet: not found for an account, unauthorized without a token
    service.answer(get("/v1/hub", f.pub_token), r);
    JAGE_CHECK(r.status == 404);
    service.answer(get("/v1/hub"), r);
    JAGE_CHECK(r.status == 401);
    const std::string folder = p::join(f.pub_feed, "hub"), file = "hub-example.jageexport", data = "example contents", sha = seed_hex(data);
    const std::string listing = R"({"format":"jage-hub-listing","version":1,"generation":1,"expires":100,"files":[{"file":")" + file +
                                R"(","size":)" + std::to_string(data.size()) + R"(,"sha256":")" + sha + R"("}]})";
    const std::string signature = key.sign_hex(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(listing.data()), listing.size())) +
                                  " hub:" + key.public_hex().substr(0, 16) + "\n";
    JAGE_CHECK(p::create_directories(folder) && p::write_text(p::join(folder, file), data) && p::write_text(p::join(folder, "hub.sig"), signature));
    JAGE_CHECK(p::write_text(p::join(folder, "hub.json"), listing + "\n"));
    service.answer(get("/v1/hub", f.pub_token), r);
    JAGE_CHECK(r.status == 404);
    JAGE_CHECK(p::write_text(p::join(folder, "hub.json"), listing));
    service.answer(get("/v1/hub", f.ven_token), r);
    JAGE_CHECK(r.status == 200 && has(body(r), "\"jage-hub-view\"") && has(body(r), file));
    jage::core::json::Value view;
    jage::core::json::ParseError why;
    JAGE_CHECK(jage::core::json::parse(body(r), view, why) && view.find("listing") != nullptr && view.find("listing")->as_string() == listing);
    const auto* signatures = view.find("signatures");
    JAGE_CHECK(signatures != nullptr && signatures->as_array().size() == 1 && signatures->as_array()[0].as_string() == signature);
    service.answer(get("/v1/hub/hub-elsewhere.jageexport", f.pub_token), r);
    JAGE_CHECK(r.status == 404);
    service.answer(get("/v1/hub/" + file, f.lic_token), r);
    JAGE_CHECK(r.status == 200 && r.body.size() == data.size());
    const auto header_of = [&](std::string_view name) {
        for (const http::Header& h : r.headers) if (h.name == name) return h.value;
        return std::string();
    };
    const std::string etag = "\"" + sha + "\"";
    JAGE_CHECK(header_of("ETag") == etag);
    // the archive by range under the listing's SHA-256, and 416 past its end
    http::Request part = get("/v1/hub/" + file, f.pub_token);
    part.headers.push_back(http::Header{"range", "bytes=0-9"});
    part.headers.push_back(http::Header{"if-range", etag});
    service.answer(part, r);
    JAGE_CHECK(r.status == 206 && r.body.size() == 10 && header_of("ETag") == etag && header_of("Content-Range") == "bytes 0-9/" + std::to_string(data.size()));
    part.headers = {http::Header{"authorization", "Bearer " + f.pub_token}, http::Header{"range", "bytes=" + std::to_string(data.size()) + "-"}};
    service.answer(part, r);
    JAGE_CHECK(r.status == 416 && header_of("Content-Range") == "bytes */" + std::to_string(data.size()));
    JAGE_CHECK(has(read(p::join(f.state, "audit.jsonl")), "\"event\":\"hub-fetch\",\"account\":\"pub\",\"file\":\"" + file + "\",\"size\":" + std::to_string(data.size()) + ",\"range\":\"0-9\""));
    // the bare folder, a climb, a second folder and another method: refused, the request never joined into a path
    for (const char* path : {"/v1/hub/", "/v1/hub/../accounts.json", "/v1/hub/a/b.jageexport", "/v1/hub/..", "/v1/hub/%2e%2e/accounts.json"}) {
        service.answer(get(path, f.pub_token), r);
        if (r.status != 404) std::printf("    %s answers %d\n", path, r.status);
        JAGE_CHECK(r.status == 404 && r.body.size() < 1024);
    }
    http::Request post = get("/v1/hub", f.pub_token);
    post.method = "POST";
    service.answer(post, r);
    JAGE_CHECK(r.status == 405);
    const std::string audit = read(p::join(f.state, "audit.jsonl"));
    JAGE_CHECK(has(audit, "\"event\":\"hub\"") && has(audit, "\"event\":\"hub-fetch\"") && has(audit, "\"reason\":\"no-hub\""));
}

JAGE_TEST(feed, an_update_keeps_the_engines_a_short_or_full_commit_or_a_whole_name_means) {
    Fixture f("feed-update-keep-commit");
    if (!f.ok) return;
    const jage::core::Command* engine = jage::core::find_command("engine");
    JAGE_CHECK(engine != nullptr);
    if (engine == nullptr) return;
    // 6 digits, 41 digits, upper-case hex and non-hex are usage errors.
    const std::string too_long(41, 'a');
    for (const std::string_view bad : {std::string_view("a1a1a1"), std::string_view(too_long), std::string_view("A1A1A1A"), std::string_view("not-a-commit")}) {
        int code = -1;
        std::string text;
        {
            StdoutFile out(p::join(f.dir, "bad-keep.out"));
            const std::vector<std::string_view> args{"update", "--keep-commit", bad};
            code = jage::core::run_command(*engine, args);
            text = out.text();
        }
        if (code != 2) std::printf("    CLI --keep-commit %.*s -> exit %d (%s)\n", static_cast<int>(bad.size()), bad.data(), code, text.c_str());
        JAGE_CHECK(code == 2 && has(text, "--keep-commit"));
    }
    {
        // the name of an engine with modules is one the option takes: the next argument is what stops this run
        StdoutFile out(p::join(f.dir, "module-keep.out"));
        const std::vector<std::string_view> args{"update", "--keep-commit", "e5e5e5e5e5e5-m0123456789ab", "--no-such-option"};
        const int code = jage::core::run_command(*engine, args);
        JAGE_CHECK(code == 2 && has(out.text(), "unknown argument --no-such-option"));
    }
    b::FeedService service;
    std::string error;
    const bool started = service.start(f.config(), "127.0.0.1", 0, error);
    JAGE_CHECK(started);
    if (!started) return;
    std::atomic<bool> stop{false};
    jage::test::Thread thread([&] { service.serve(stop); });
    const std::string url = "http://127.0.0.1:" + std::to_string(service.port());
    const std::string home = p::join(f.dir, "home"), access = p::join(f.dir, "pub.jageaccess");
    JAGE_CHECK(write_private(access, b::write_feed_access(b::FeedAccess{url, f.pub_token, {}, "pub", wall_seconds() + 86400})));
    b::FeedSource pub;
    JAGE_CHECK(b::feed_source_from_access(access, {}, pub, error));
    const auto publish = [&](const std::string& commit) {
        b::EnginePackOptions ep;
        ep.root = make_standin(p::join(f.dir, "engines/" + commit), commit, "mode=contract\n", b::engine_version_name(), b::engine_modules_part(commit).empty() ? "" : "sea");
        ep.feed = f.pub_feed;
        ep.signing_key = dev_seed("public");
        b::ExportPackResult r;
        std::string why;
        JAGE_CHECK(b::pack_engine(ep, r, why));
    };
    const auto folder_of = [&](const std::string& commit) { return p::join(p::join(home, commit), std::string(b::kEngineFolder)); };
    const std::vector<std::string> kept{"a1a1a1a1a1a1", "b2b2b2b2b2b2", "e5e5e5e5e5e5-m0123456789ab", "f6f6f6f6f6f6-mabcdefabcdef", "a9a9a9a9a9a9"};
    std::vector<std::string> before = kept;
    before.insert(before.end(), {"c3c3c3c3c3c3", "e5e5e5e5e5e5-m999999999999"});
    for (const std::string& c : before) {
        publish(c);
        b::EngineInstallOptions io;
        io.commit = c;
        b::InstalledEngine x;
        JAGE_CHECK(b::install_engine_from_feed(home, pub, io, x, error));
    }
    b::InstalledEngine cur;
    JAGE_CHECK(b::use_engine(home, "c3c3c3c3c3c3", cur, error));
    publish("d4d4d4d4d4d4");
    // what a launcher passes of its projects and running editors: short, full, with modules, in capitals, and values that name no engine and stop no update
    b::EngineUpdateOptions uo;
    uo.home = home;
    uo.sources = {pub};
    uo.keep = 1;
    uo.keep_commits = {"a1a1a1a", "b2b2b2b2b2b20000000000000000000000000000", "e5e5e5e5e5e5-m0123456789ab", "f6f6f6f6f6f60000000000000000000000000000", "A9A9A9A", "unknown", "not a commit", ""};
    b::EngineUpdateResult res;
    const bool updated = b::update_engine(uo, res, error);
    if (!updated) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(updated && res.updated && res.engine.manifest.engine_commit == "d4d4d4d4d4d4");
    std::vector<std::string> removed = res.removed;
    std::sort(removed.begin(), removed.end());
    JAGE_CHECK(removed == std::vector<std::string>({"c3c3c3c3c3c3", "e5e5e5e5e5e5-m999999999999"}));
    for (const std::string& c : kept) {
        const bool said = std::any_of(res.warnings.begin(), res.warnings.end(), [&](const std::string& w) { return has(w, c) && has(w, "stays: it is kept for a project"); });
        if (!said || !p::exists(folder_of(c))) std::printf("    %s: %s, %s\n", c.c_str(), p::exists(folder_of(c)) ? "installed" : "gone", said ? "named" : "not named");
        JAGE_CHECK(said && p::exists(folder_of(c)));
    }
    for (const std::string& c : removed) JAGE_CHECK(!p::exists(folder_of(c)));
    stop = true;
    thread.join();
}

JAGE_TEST(feed, a_named_feed_must_offer_a_single_copy_of_an_editor_version) {
    Fixture f("editor-feed");
    if (!f.ok) return;
    const EnvVar home("JAGE_EXPORT_HOME", p::join(f.dir, "home"));
    resign_index(f.pub_feed, [](std::string& text) {
        json::Value index;
        json::ParseError why;
        JAGE_CHECK(json::parse(text, index, why));
        auto& entries = index.find("packages")->as_array();
        auto second = entries.front();
        second.set("kind", json::Value("editor"));
        second.set("editor_version", json::Value("1.0.0"));
        entries.front() = second;
        second.set("file", json::Value("second.jageexport"));
        entries.push_back(second);
        text = json::write(index);
    }, dev_seed("public"));
    std::string error, signing;
    JAGE_CHECK(b::add_feed_source({}, b::FeedSource{"tools", f.pub_feed, {}, {}}, error));
    b::EditorPackageChange request;
    request.feed = "tools";
    request.name = "crate";
    request.version = "1.0.0";
    JAGE_CHECK(!b::install_editor_package(request, signing, error));
    JAGE_CHECK(error.contains("tools") && error.contains("crate 1.0.0") && error.contains("twice"));
}
