// GC configuration per platform profile (manual chapter 22).
#include <algorithm>
#include <array>
#include <bit>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>

#include "jage/core/diagnostics.hpp"
#include "jage/core/version.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/memory.hpp"
#include "jage/platform/platform_data.hpp"
#include "jage/platform/process.hpp"
#include "jage/scripting/host.hpp"

namespace jage::scripting {
namespace {

constexpr std::uint64_t kMiB = 1024ull * 1024ull;

// the table of manual chapter 22, "GC configuration per platform profile"
constexpr std::array<GcProfile, 5> kProfiles{{
    {"desktop", "Windows, macOS and Linux clients", false, true, 64 * kMiB, 0, 0, 1 * kMiB, false, true, 256 * kMiB},
    {"editor", "the editor: as desktop, with the runtime's region size for larger tool heaps", false, true, 64 * kMiB, 0, 0, 0, false, true, 256 * kMiB},
    {"mobile", "iOS and Android", false, true, 16 * kMiB, 5, 0, 1 * kMiB, false, true, 64 * kMiB},
    {"console", "consoles: a fixed memory budget under a hard heap limit", false, true, 32 * kMiB, 0, 1024 * kMiB, 1 * kMiB, false, true, 128 * kMiB},
    {"server", "headless servers: rooms are worlds in one process", true, true, 0, 0, 0, 0, true, false, 0},
}};

std::string number(std::uint64_t v) { return std::to_string(v); }
std::string hex(std::uint64_t v) {
    char b[24];
    std::snprintf(b, sizeof b, "%llx", static_cast<unsigned long long>(v));
    return b;
}

#if defined(__APPLE__)
// The first segment that holds the machine's memory, 0 for the runtime's own 256 MiB (manual 22, "The heap's start range on Apple systems").
std::uint64_t first_segment_bytes() noexcept {
    static const std::uint64_t bytes = [] {
        // the start range is twice the first segment, and as much again has to stay free
        for (std::uint64_t size = std::bit_ceil(platform::physical_memory_bytes()); size > 256 * kMiB; size /= 2)
            if (void* range = platform::reserve_address_space(4 * size)) {
                platform::release_address_space(range, 4 * size);
                return size;
            }
        return std::uint64_t{0};
    }();
    return bytes;
}
#endif

constexpr std::array<std::string_view, 5> kByteFields{"gen0_bytes", "conserve_memory", "heap_hard_limit", "region_bytes", "no_gc_region_bytes"};
constexpr std::array<std::string_view, 4> kFlagFields{"server", "concurrent", "datas", "sustained_low_latency"};

// What is wrong with a port's profile in its platform data; empty when it is well formed or absent.
std::string port_gc_profile_error(std::string_view name, const core::json::Value* v) {
    if (v == nullptr) return {};
    const std::string where = "the platform data's gc_profiles." + std::string(name);
    if (v->type() != core::json::Type::Object) return where + " is not an object";
    for (const auto& member : v->as_object())
        if (std::find(kByteFields.begin(), kByteFields.end(), member.first) == kByteFields.end() && std::find(kFlagFields.begin(), kFlagFields.end(), member.first) == kFlagFields.end())
            return where + "." + member.first + " is no field of a GC profile";
    for (const std::string_view k : kByteFields)
        if (const core::json::Value* x = v->find(k); x != nullptr && (x->type() != core::json::Type::Int || x->as_int() < 0 || (k == "conserve_memory" && x->as_int() > 9)))
            return where + "." + std::string(k) + " is not a whole number " + (k == "conserve_memory" ? "from 0 to 9" : "of bytes, 0 or more");
    for (const std::string_view k : kFlagFields)
        if (const core::json::Value* x = v->find(k); x != nullptr && x->type() != core::json::Type::Bool) return where + "." + std::string(k) + " is not true or false";
    return {};
}

// A port's profile from its platform data ("gc_profiles", manual 22), kept for the process once read; a malformed one is refused.
const GcProfile* port_gc_profile(std::string_view name) noexcept {
    static std::mutex mutex;
    static std::deque<std::string> names;
    static std::deque<GcProfile> loaded;
    std::lock_guard lock(mutex);
    for (const GcProfile& p : loaded)
        if (p.name == name) return &p;
    const core::json::Value* v = platform::platform_data_member("gc_profiles", name);
    if (v == nullptr || !port_gc_profile_error(name, v).empty()) return nullptr;
    const auto u64 = [&](std::string_view k) { const core::json::Value* x = v->find(k); return x != nullptr ? static_cast<std::uint64_t>(x->as_int()) : std::uint64_t{0}; };
    const auto flag = [&](std::string_view k, bool fallback) { const core::json::Value* x = v->find(k); return x != nullptr && x->type() == core::json::Type::Bool ? x->as_bool() : fallback; };
    names.emplace_back(name);
    GcProfile p{};
    p.name = names.back();
    p.doc = "a platform port's profile (JAGE_PLATFORM_DATA)";
    p.server = flag("server", false);
    p.concurrent = flag("concurrent", true);
    p.gen0_bytes = u64("gen0_bytes");
    p.conserve_memory = static_cast<std::uint32_t>(u64("conserve_memory"));
    p.heap_hard_limit = u64("heap_hard_limit");
    p.region_bytes = u64("region_bytes");
    p.datas = flag("datas", false);
    p.sustained_low_latency = flag("sustained_low_latency", true);
    p.no_gc_region_bytes = u64("no_gc_region_bytes");
    loaded.push_back(p);
    return &loaded.back();
}

}  // namespace

std::span<const GcProfile> gc_profiles() noexcept { return kProfiles; }

const GcProfile* find_gc_profile(std::string_view name) noexcept {
    for (const GcProfile& p : kProfiles)
        if (p.name == name) return &p;
    return port_gc_profile(name);
}

std::string gc_profile_error(std::string_view name) {
    for (const GcProfile& p : kProfiles)
        if (p.name == name) return {};
    return port_gc_profile_error(name, platform::platform_data_member("gc_profiles", name));
}

std::string gc_profile_missing(std::string_view name) {
    std::string why = gc_profile_error(name);
    return why.empty() ? "no GC profile " + std::string(name) : why;
}

const GcProfile& default_gc_profile() noexcept {
    const std::string_view build = core::profile_name();
    if (build == "server") return *find_gc_profile("server");
    if (build == "editor") return *find_gc_profile("editor");
    return *find_gc_profile("desktop");
}

std::vector<std::pair<std::string, std::string>> gc_runtime_properties(const GcProfile& p) {
    std::vector<std::pair<std::string, std::string>> out;
    out.emplace_back("System.GC.Server", p.server ? "true" : "false");
    out.emplace_back("System.GC.Concurrent", p.concurrent ? "true" : "false");
    out.emplace_back("System.GC.DynamicAdaptationMode", p.datas ? "1" : "0");
    if (p.conserve_memory != 0) out.emplace_back("System.GC.ConserveMemory", number(p.conserve_memory));
    if (p.heap_hard_limit != 0) out.emplace_back("System.GC.HeapHardLimit", number(p.heap_hard_limit));
    if (p.region_bytes != 0) out.emplace_back("System.GC.RegionSize", number(p.region_bytes));
    // read by Jage.Runtime through AppContext in both CoreCLR and NativeAOT
    out.emplace_back("Jage.Gc.Profile", std::string(p.name));
    out.emplace_back("Jage.Gc.SustainedLowLatency", p.sustained_low_latency ? "true" : "false");
    out.emplace_back("Jage.Gc.NoGcRegionBytes", number(p.no_gc_region_bytes));
    return out;
}

std::vector<std::pair<std::string, std::string>> gc_environment(const GcProfile& p) {
    std::vector<std::pair<std::string, std::string>> out;
    if (p.gen0_bytes != 0) out.emplace_back("DOTNET_GCgen0size", hex(p.gen0_bytes));  // no runtimeconfig name exists for it
    // NativeAOT 10.0.12 picks server GC from the environment only (measured: the embedded System.GC.Server knob is ignored)
    if (p.server) out.emplace_back("DOTNET_gcServer", "1");
#if defined(__APPLE__)
    if (const std::uint64_t first = p.heap_hard_limit == 0 ? first_segment_bytes() : 0; first != 0) out.emplace_back("DOTNET_GCSegmentSize", hex(first));
#endif
    return out;
}

bool apply_gc_environment(const GcProfile& p, bool warn_if_started) {
    const auto env = gc_environment(p);
    if (!jobs::started()) {
        for (const auto& [k, v] : env) (void)platform::set_env(k, v);
        return true;
    }
    std::string missing;
    for (const auto& [k, v] : env) {
        std::string cur;
        if (platform::get_env(k, cur) && cur == v) continue;
        if (!missing.empty()) missing += ", ";
        missing += k + "=" + v + (cur.empty() ? " (unset)" : " (is " + cur + ")");
    }
    if (missing.empty()) return true;
    if (warn_if_started) {
        core::emit(core::Severity::Warning, "scripting",
                   "GC profile " + std::string(p.name) + ": environment knobs not applied after the job system started (" + missing +
                       "); pass --gc at process start or set them before jobs start");
    }
    return false;
}

std::string gc_msbuild(const GcProfile& p) {
    std::string out = "<Project>\n  <!-- generated by jage script gc from the GC profile " + std::string(p.name) + " -->\n  <ItemGroup>\n";
    for (const auto& [k, v] : gc_runtime_properties(p)) out += "    <RuntimeHostConfigurationOption Include=\"" + k + "\" Value=\"" + v + "\" />\n";
    out += "  </ItemGroup>\n  <PropertyGroup>\n    <JageGcProfile>" + std::string(p.name) + "</JageGcProfile>\n";
    // NativeAOT links the GC flavour as a library: these properties choose it
    out += std::string("    <ServerGarbageCollector>") + (p.server ? "true" : "false") + "</ServerGarbageCollector>\n";
    out += std::string("    <IlcLinkServerGC>") + (p.server ? "true" : "false") + "</IlcLinkServerGC>\n";
    out += std::string("    <ConcurrentGarbageCollection>") + (p.concurrent ? "true" : "false") + "</ConcurrentGarbageCollection>\n";
    out += std::string("    <GarbageCollectionAdaptationMode>") + (p.datas ? "1" : "0") + "</GarbageCollectionAdaptationMode>\n";
    out += "    <JageGcGen0Size>" + (p.gen0_bytes != 0 ? hex(p.gen0_bytes) : std::string()) + "</JageGcGen0Size>\n";
    out += "  </PropertyGroup>\n</Project>\n";
    return out;
}

}  // namespace jage::scripting
