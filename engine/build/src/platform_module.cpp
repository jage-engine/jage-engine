// Platform modules: the registry, the tool call of their checks and jage doctor's scope (manual 28, "Platform modules").
#include "jage/build/platform_module.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/exporter.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "modules/host_checks.hpp"

namespace jage::build {

namespace modules {
bool version_at_least(std::string_view version, std::string_view minimum) noexcept {
    while (!version.empty() || !minimum.empty()) {
        std::uint64_t a = 0, b = 0;
        while (!version.empty() && version.front() >= '0' && version.front() <= '9') { a = a * 10 + static_cast<std::uint64_t>(version.front() - '0'); version.remove_prefix(1); }
        while (!minimum.empty() && minimum.front() >= '0' && minimum.front() <= '9') { b = b * 10 + static_cast<std::uint64_t>(minimum.front() - '0'); minimum.remove_prefix(1); }
        if (a != b) return a > b;
        if (!version.empty() && version.front() != '.') return false;
        if (!minimum.empty() && minimum.front() != '.') return true;
        if (!version.empty()) version.remove_prefix(1);
        if (!minimum.empty()) minimum.remove_prefix(1);
    }
    return true;
}

std::string_view native_linker_fix(std::string_view host) noexcept {
    if (host == "windows") return "install the Build Tools for Visual Studio 2022 (https://aka.ms/vs/17/release/vs_BuildTools.exe, about 3 GB) with the workload Desktop development with C++, or add that workload to a Visual Studio 2022 or later";
    if (host == "macos") return "run xcode-select --install and accept Apple's Command Line Tools, about 0.9 GB";
    if (host == "linux") return "install clang: sudo apt-get install clang (Ubuntu), sudo dnf install clang (Fedora, RHEL), sudo apk add clang build-base (Alpine)";
    return {};
}
}  // namespace modules

constinit core::Registry<PlatformModuleEntry> platform_module_registry{"platform modules", "build", [](const PlatformModuleEntry& e) noexcept { return e.platform; }};

const PlatformModule* find_platform_module(std::string_view platform) noexcept {
    const PlatformModuleEntry* e = platform_module_registry.find(platform);
    return e == nullptr ? nullptr : e->module;
}

bool links_finished_csharp(const Finding& f) noexcept { return f.id == "native-linker" || f.id == "native-compiler"; }

std::string native_linker_missing(std::string_view platform, std::string_view project) {
    const PlatformModule* m = platform == host_platform() ? find_platform_module(platform) : nullptr;
    if (m == nullptr) return {};
    std::vector<Finding> found;
    m->check(export_home(), project, found);
    for (const Finding& f : found) if (links_finished_csharp(f) && f.severity == Finding::Severity::Error) return f.summary + ": " + f.fix;
    return {};
}

std::span<const ToolPart> PlatformModule::parts() const { return {}; }
std::string_view PlatformModule::licence_source() const { return {}; }
std::span<const ToolLicence> PlatformModule::licences() const { return {}; }
bool PlatformModule::environment_ready(bool, std::string&) const { return false; }

bool PlatformModule::fix(const ModuleFix&, std::string_view finding, std::string&, std::string& error) const {
    error = "the " + std::string(platform()) + " module runs no fix for " + std::string(finding);
    return false;
}

bool run_module_fix(const PlatformModule& module, const ModuleFix& with, std::string& finding, std::string& done, std::vector<Finding>& after, std::string& error) {
    done.clear();
    after.clear();
    const std::string prefix = "platform." + std::string(module.platform()) + ".";
    // a full id of another module is that module's finding
    if (finding.starts_with("platform.") && !finding.starts_with(prefix)) {
        const std::string other = finding.substr(9, finding.find('.', 9) == std::string::npos ? std::string::npos : finding.find('.', 9) - 9);
        error = finding + " is a finding of the " + other + " module, not of the " + std::string(module.platform()) + " module: jage engine module fix " + other + " --finding " + finding;
        return false;
    }
    const std::string local = finding.starts_with(prefix) ? finding.substr(prefix.size()) : finding;
    finding = prefix + local;
    std::vector<Finding> now;
    module.check(with.home, with.project, now);
    const auto it = std::find_if(now.begin(), now.end(), [&](const Finding& f) { return f.id == local; });
    if (it == now.end()) {
        std::string ids;
        for (const Finding& f : now) ids += (ids.empty() ? "" : ", ") + f.id;
        error = "this machine has no finding " + finding + " now; the " + std::string(module.platform()) + " module reports: " + (ids.empty() ? std::string("none") : ids);
        return false;
    }
    if (!it->runnable) { error = finding + " has no fix jage runs: " + (it->fix.empty() ? std::string("it needs none") : it->fix); return false; }
    if (!module.fix(with, local, done, error)) return false;
    module.check(with.home, with.project, after);
    for (Finding& f : after) f.id = prefix + f.id;
    return true;
}

ToolAnswer call_tool(std::string_view program, std::span<const std::string> args, int seconds) {
    ToolAnswer a;
    const std::vector<std::string_view> views(args.begin(), args.end());
    // no shell, no input; ended with everything it started after `seconds`, read as it writes, so a quick tool costs its own time alone
    platform::Process p;
    if (!p.start(platform::ProgramClass::Toolchain, program, views, {}, true, {}, platform::ProcessTree::Whole)) return a;
    p.close_stdin();
    const std::int64_t deadline = platform::monotonic_ns() + static_cast<std::int64_t>(seconds) * 1000000000LL;
    std::int64_t gone = 0;
    bool out_open = true, err_open = true;
    while ((out_open || err_open) && platform::monotonic_ns() < deadline) {
        if (out_open && !p.read(a.output, 10)) out_open = false;
        if (err_open && !p.read_stderr(a.errors, out_open ? 0 : 10)) err_open = false;
        // a process the tool left behind holds its pipes: the tool's own end decides
        if (gone == 0 && !p.running()) gone = platform::monotonic_ns();
        if (gone != 0 && platform::monotonic_ns() - gone > 2000000000LL) break;
    }
    const std::int64_t left_ms = std::max<std::int64_t>(0, (deadline - platform::monotonic_ns()) / 1000000);
    const int code = p.wait(static_cast<int>(std::min<std::int64_t>(left_ms, 1000000)));
    if (p.running()) {
        p.kill();
        (void)p.wait(2000);
        a.started = true;
        a.timed_out = true;
        return a;
    }
    a.exit_code = p.term_signal() != 0 ? -1 : code;
    // the start's own refusal: the program does not run (POSIX reports it from the child)
    a.started = !(a.exit_code == 127 && a.errors.starts_with(std::string(program) + ": cannot run it"));
    return a;
}

std::string tool_home(std::string_view home) { return platform::join(home.empty() ? export_home() : std::string(home), "tools"); }

std::string tool_host() {
#if defined(__aarch64__) || defined(_M_ARM64)
    const char* arch = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    const char* arch = "x64";
#else
    const char* arch = "other";
#endif
    return host_platform() + "-" + arch;
}

const ToolArchive* archive_for_host(const ToolPart& part, std::string_view host) {
    for (const ToolArchive& a : part.archives)
        if (a.host.empty() || a.host == host) return &a;
    return nullptr;
}

std::string tool_part_folder(std::string_view tool_home, const ToolPart& part) { return platform::join(std::string(tool_home), std::string(part.folder)); }

std::string tool_part_root(std::string_view tool_home, const ToolPart& part, std::string_view host) {
    const std::string folder = tool_part_folder(tool_home, part);
    const ToolArchive* a = archive_for_host(part, host);
    return a == nullptr || a->home_subpath.empty() ? folder : platform::join(folder, std::string(a->home_subpath));
}

ToolPartState read_tool_part(std::string_view folder, ToolPartRecord& out, std::string& error) {
    out = ToolPartRecord{};
    const std::string file = platform::join(std::string(folder), std::string(kToolPartFile));
    std::string text;
    if (!platform::is_directory(folder) || !platform::read_text(file, text)) { error = "no " + file; return ToolPartState::Missing; }
    core::json::Value v;
    core::json::ParseError perr;
    if (!core::json::parse(text, v, perr) || v.type() != core::json::Type::Object) { error = file + " is no JSON object"; return ToolPartState::Broken; }
    const core::json::Value* format = v.find("format");
    const core::json::Value* version = v.find("version");
    if (format == nullptr || format->type() != core::json::Type::String || format->as_string() != kToolPartFormat || version == nullptr || version->type() != core::json::Type::Int) {
        error = file + " is no " + std::string(kToolPartFormat) + " file";
        return ToolPartState::Broken;
    }
    if (version->as_int() > kToolFormatVersion) { error = file + " was written by a newer engine"; return ToolPartState::Newer; }
    const auto text_of = [&](const char* name) { const core::json::Value* m = v.find(name); return m != nullptr && m->type() == core::json::Type::String ? m->as_string() : std::string(); };
    const auto count_of = [&](const char* name) { const core::json::Value* m = v.find(name); return m != nullptr && m->type() == core::json::Type::Int && m->as_int() >= 0 ? static_cast<std::uint64_t>(m->as_int()) : std::uint64_t{0}; };
    out.id = text_of("id");
    out.version = text_of("part_version");
    out.host = text_of("host");
    out.archive_sha256 = text_of("archive_sha256");
    out.files = count_of("files");
    out.bytes = count_of("bytes");
    if (out.id.empty() || out.version.empty()) { error = file + " names no part and version"; return ToolPartState::Broken; }
    return ToolPartState::Installed;
}

namespace {

// "key=value" lines; a line starting with # is a comment, a value in double quotes loses them
bool property_value(std::string_view text, std::string_view key, std::string& value) {
    for (std::size_t at = 0; at < text.size();) {
        const std::size_t end = std::min(text.find('\n', at), text.size());
        std::string_view line = text.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.remove_suffix(1);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t')) line.remove_prefix(1);
        if (line.empty() || line.front() == '#') continue;
        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) continue;
        std::string_view name = line.substr(0, eq), v = line.substr(eq + 1);
        while (!name.empty() && (name.back() == ' ' || name.back() == '\t')) name.remove_suffix(1);
        if (name != key) continue;
        while (!v.empty() && (v.front() == ' ' || v.front() == '\t')) v.remove_prefix(1);
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        value = std::string(v);
        return true;
    }
    return false;
}

}  // namespace

bool check_version_keys(std::string_view root, const ToolPart& part, std::string& error) {
    for (const ToolVersionKey& k : part.version_keys) {
        const std::string file = platform::join(std::string(root), std::string(k.file));
        std::string text, value;
        if (!platform::read_text(file, text)) { error = "the " + std::string(part.id) + " part has no " + file; return false; }
        if (!property_value(text, k.key, value)) { error = file + " has no " + std::string(k.key) + ", the " + std::string(part.id) + " part needs " + std::string(k.key) + "=" + std::string(k.value); return false; }
        if (value != k.value) { error = file + " says " + std::string(k.key) + "=" + value + ", the " + std::string(part.id) + " part needs " + std::string(k.value); return false; }
    }
    return true;
}

bool quick_check_part(std::string_view tool_home, const ToolPart& part, std::string& error) {
    const std::string host = tool_host();
    const ToolArchive* a = archive_for_host(part, host);
    if (a == nullptr) { error = "no " + std::string(part.id) + " archive is pinned for " + host; return false; }
    ToolPartRecord r;
    const std::string folder = tool_part_folder(tool_home, part);
    if (read_tool_part(folder, r, error) != ToolPartState::Installed) return false;
    const bool package = part.folder.starts_with("packages/");
    if (package && r.archive_sha256 != a->sha256) { error = folder + " has a different archive hash from the package pin"; return false; }
    const bool newer_serves = !package && part.shared_folder && r.id == part.id && r.version != part.version && modules::version_at_least(r.version, part.version);
    if (!newer_serves && (r.id != part.id || r.version != part.version)) { error = folder + " holds " + r.id + " " + r.version + ", not " + std::string(part.id) + " " + std::string(part.version); return false; }
    const std::string root = tool_part_root(tool_home, part, host);
    if (!newer_serves && !check_version_keys(root, part, error)) return false;
    for (const std::string_view t : a->tools) {
        platform::FileInfo info;
        const std::string file = platform::join(root, std::string(t));
        if (!platform::stat(file, info) || info.directory || info.size == 0) { error = "the " + std::string(part.id) + " part has no " + file; return false; }
    }
    return true;
}

core::DoctorScope doctor_scope(std::span<const std::string> platforms, std::string_view project, bool offline, std::string_view home) {
    core::DoctorScope s;
    s.home = home.empty() ? export_home() : std::string(home);
    s.project = project.empty() ? std::string() : platform::normalize(project);
    s.offline = offline;
    s.platforms_named = !platforms.empty();
    if (platforms.empty())
        for (const Exporter* e : exporters()) s.platforms.emplace_back(e->name());
    else
        s.platforms.assign(platforms.begin(), platforms.end());
    return s;
}

}  // namespace jage::build
