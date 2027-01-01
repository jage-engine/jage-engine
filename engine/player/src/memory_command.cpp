// Memory budget formula, jage-memory-1 JSON format and `jage memory` CLI command (manual 26, "Memory budget").
#include <algorithm>
#include <charconv>
#include <cinttypes>
#include <cstdio>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "options.hpp"
#include "jage/core/command.hpp"
#include "jage/core/json.hpp"
#include "jage/core/memory.hpp"
#include "jage/platform/file.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/scene_clipmap.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scripting/host.hpp"

namespace jage::player {

std::uint64_t clipmap_budget_bytes(std::string_view tier) noexcept {
    tier = detail::memory_budget_tier(tier);
    renderer::SceneClipmapTier ct = renderer::SceneClipmapTier::Off;
    if (tier == "low") ct = renderer::SceneClipmapTier::Low;
    else if (tier == "medium") ct = renderer::SceneClipmapTier::Medium;
    else if (tier == "high") ct = renderer::SceneClipmapTier::High;
    else return 0;
    return renderer::scene_clipmap_budget_bytes(ct);
}

MemoryBudget memory_budget(std::string_view tier, std::uint32_t width, std::uint32_t height, bool dynamic_gi) noexcept {
    constexpr std::uint64_t kMiB = 1ull << 20;
    tier = detail::memory_budget_tier(tier);
    std::uint64_t fixed = 0, per_pixel = 0;
    if (tier == "low") { fixed = 64 * kMiB; per_pixel = 28; }
    else if (tier == "medium") { fixed = 96 * kMiB; per_pixel = 68; }
    else if (tier == "high") { fixed = 224 * kMiB; per_pixel = 108; }
    else return {};
    const std::uint64_t adder = dynamic_gi ? clipmap_budget_bytes(tier) : 0;
    const std::uint64_t pixels = static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
    const std::uint64_t total = fixed + adder + per_pixel * pixels;
    return MemoryBudget{fixed, per_pixel, adder, total, total + kSystemShareBytes};
}

namespace {

using core::json::Array;
using core::json::Object;
using core::json::Type;
using core::json::Value;

constexpr std::string_view kFormat = "jage-memory-1";

struct MemoryDoc {
    std::string backend = "none";
    std::string quality_tier;
    std::string budget_tier;
    std::uint32_t width = 0, height = 0;
    std::uint64_t frames = 0;
    bool dynamic_gi = false;
    std::uint64_t clipmap_bytes = 0;
    std::uint64_t heap_bytes = 0, committed_bytes = 0, device_bytes = 0, engine_owned_bytes = 0, footprint_bytes = 0, budget_bytes = 0, footprint_budget_bytes = 0;
    std::string heap_source = "unknown", device_source = "none";
    core::DeviceMemoryModel device_memory_model = core::DeviceMemoryModel::None;
    std::vector<core::MemoryRow> rows;
};

bool is_headless_backend(std::string_view backend) noexcept {
    return backend.empty() || backend == "none" || backend == "null" || backend == "headless" || backend == "server";
}

double mib(std::uint64_t bytes) noexcept { return static_cast<double>(bytes) / 1048576.0; }

bool parse_kind(std::string_view text, core::MemoryKind& out) noexcept {
    if (text == "heap") { out = core::MemoryKind::Heap; return true; }
    if (text == "device") { out = core::MemoryKind::Device; return true; }
    if (text == "committed") { out = core::MemoryKind::Committed; return true; }
    if (text == "mapped") { out = core::MemoryKind::Mapped; return true; }
    if (text == "managed") { out = core::MemoryKind::Managed; return true; }
    if (text == "kept") { out = core::MemoryKind::Kept; return true; }
    return false;
}

template <typename T>
bool parse_uint(std::string_view text, T& out) noexcept {
    if (text.empty()) return false;
    T value = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (ec != std::errc{} || ptr != text.data() + text.size()) return false;
    out = value;
    return true;
}

bool parse_size(std::string_view text, std::uint32_t& w, std::uint32_t& h) noexcept {
    const std::size_t x = text.find('x');
    if (x == std::string_view::npos) return false;
    return parse_uint(text.substr(0, x), w) && parse_uint(text.substr(x + 1), h) && w > 0 && h > 0;
}

MemoryDoc doc_from_report(const Report& r) {
    MemoryDoc d;
    d.backend = r.backend.empty() ? std::string("none") : r.backend;
    d.quality_tier = r.quality_tier;
    d.budget_tier = !r.quality_tier_base.empty() ? r.quality_tier_base : r.quality_tier;
    d.width = r.width;
    d.height = r.height;
    d.frames = r.frames;
    d.dynamic_gi = r.dynamic_gi;
    d.clipmap_bytes = r.clipmap_bytes;
    d.heap_bytes = r.memory.heap_in_use;
    d.heap_source = r.memory.heap_source;
    d.committed_bytes = r.memory.committed;
    d.device_bytes = r.memory.device_allocated;
    d.device_source = r.memory.device_source;
    d.device_memory_model = r.memory.device_memory_model;
    d.engine_owned_bytes = r.memory.engine_owned();
    d.footprint_bytes = r.memory.footprint != 0 ? r.memory.footprint : r.footprint_bytes;
    if (!is_headless_backend(d.backend) && d.width > 0 && d.height > 0) {
        const MemoryBudget b = memory_budget(d.budget_tier, d.width, d.height, d.dynamic_gi);
        d.budget_bytes = b.total;
        d.footprint_budget_bytes = b.footprint;
    }
    d.rows = r.memory.rows;
    return d;
}

MemoryDoc doc_from_process() {
    const core::MemoryReport m = core::memory_report();
    MemoryDoc d;
    d.backend = m.device_source == "none" ? "none" : "process";
    d.heap_bytes = m.heap_in_use;
    d.heap_source = m.heap_source;
    d.committed_bytes = m.committed;
    d.device_bytes = m.device_allocated;
    d.device_source = m.device_source;
    d.device_memory_model = m.device_memory_model;
    d.engine_owned_bytes = m.engine_owned();
    d.footprint_bytes = m.footprint;
    d.rows = m.rows;
    return d;
}

Value doc_to_json(const MemoryDoc& d) {
    const auto u64 = [](std::uint64_t v) { return Value(static_cast<std::int64_t>(v)); };
    Object o;
    o.emplace_back("format", Value(std::string(kFormat)));
    o.emplace_back("backend", Value(d.backend));
    o.emplace_back("quality_tier", Value(d.quality_tier));
    if (!d.budget_tier.empty() && d.budget_tier != d.quality_tier) o.emplace_back("budget_tier", Value(d.budget_tier));
    o.emplace_back("width", u64(d.width));
    o.emplace_back("height", u64(d.height));
    o.emplace_back("frames", u64(d.frames));
    o.emplace_back("heap_bytes", u64(d.heap_bytes));
    o.emplace_back("heap_source", Value(d.heap_source));
    o.emplace_back("committed_bytes", u64(d.committed_bytes));
    o.emplace_back("device_bytes", u64(d.device_bytes));
    o.emplace_back("device_source", Value(d.device_source));
    o.emplace_back("device_memory_model", Value(std::string(core::device_memory_model_name(d.device_memory_model))));
    o.emplace_back("engine_owned_bytes", u64(d.engine_owned_bytes));
    o.emplace_back("footprint_bytes", u64(d.footprint_bytes));
    o.emplace_back("dynamic_gi", Value(d.dynamic_gi));
    o.emplace_back("clipmap_bytes", u64(d.clipmap_bytes));
    o.emplace_back("budget_bytes", u64(d.budget_bytes));
    o.emplace_back("footprint_budget_bytes", u64(d.footprint_budget_bytes));
    Array rows;
    rows.reserve(d.rows.size());
    for (const core::MemoryRow& row : d.rows) {
        Object ro;
        ro.emplace_back("name", Value(row.name));
        ro.emplace_back("subsystem", Value(row.subsystem));
        ro.emplace_back("kind", Value(std::string(core::memory_kind_name(row.kind))));
        ro.emplace_back("bytes", u64(row.bytes));
        ro.emplace_back("count", u64(row.count));
        ro.emplace_back("deferred", Value(row.deferred));
        ro.emplace_back("texture", Value(row.texture));
        ro.emplace_back("transient_reserved", u64(row.transient_reserved));
        ro.emplace_back("rule", Value(row.rule));
        rows.emplace_back(std::move(ro));
    }
    o.emplace_back("rows", Value(std::move(rows)));
    return Value(std::move(o));
}

bool read_u64(const Value& obj, std::string_view key, std::uint64_t& out) {
    const Value* v = obj.find(key);
    if (v == nullptr || v->type() != Type::Int || v->as_int() < 0) return false;
    out = static_cast<std::uint64_t>(v->as_int());
    return true;
}

bool read_str(const Value& obj, std::string_view key, std::string& out) {
    const Value* v = obj.find(key);
    if (v == nullptr || v->type() != Type::String) return false;
    out = v->as_string();
    return true;
}

bool parse_doc_file(const std::string& path, MemoryDoc& out, std::string& error) {
    std::string text;
    if (!platform::read_text(path, text)) { error = "cannot read " + path; return false; }
    Value root;
    core::json::ParseError perr;
    if (!core::json::parse(text, root, perr) || root.type() != Type::Object) {
        error = path + ": invalid JSON" + (perr.message.empty() ? "" : ": " + perr.message);
        return false;
    }
    std::string fmt;
    if (!read_str(root, "format", fmt) || fmt != kFormat) {
        error = path + ": expected format " + std::string(kFormat);
        return false;
    }
    MemoryDoc d;
    std::uint64_t w = 0, h = 0;
    if (!read_str(root, "backend", d.backend) || !read_str(root, "quality_tier", d.quality_tier) ||
        !read_u64(root, "width", w) || !read_u64(root, "height", h) || !read_u64(root, "frames", d.frames) ||
        !read_u64(root, "heap_bytes", d.heap_bytes) || !read_str(root, "heap_source", d.heap_source) ||
        !read_u64(root, "device_bytes", d.device_bytes) || !read_str(root, "device_source", d.device_source) ||
        !read_u64(root, "engine_owned_bytes", d.engine_owned_bytes) || !read_u64(root, "footprint_bytes", d.footprint_bytes) ||
        !read_u64(root, "budget_bytes", d.budget_bytes)) {
        error = path + ": missing or invalid jage-memory-1 fields";
        return false;
    }
    d.width = static_cast<std::uint32_t>(w);
    d.height = static_cast<std::uint32_t>(h);
    if (root.find("committed_bytes") != nullptr && !read_u64(root, "committed_bytes", d.committed_bytes)) {
        error = path + ": invalid committed_bytes";
        return false;
    }
    if (root.find("footprint_budget_bytes") != nullptr && !read_u64(root, "footprint_budget_bytes", d.footprint_budget_bytes)) {
        error = path + ": invalid footprint_budget_bytes";
        return false;
    }
    if (const Value* dm = root.find("device_memory_model"); dm != nullptr) {
        if (dm->type() != Type::String || !core::device_memory_model_from_name(dm->as_string(), d.device_memory_model)) {
            error = path + ": invalid device_memory_model";
            return false;
        }
    }
    if (const Value* dg = root.find("dynamic_gi"); dg != nullptr) {
        if (dg->type() != Type::Bool) { error = path + ": invalid dynamic_gi"; return false; }
        d.dynamic_gi = dg->as_bool();
    }
    if (root.find("clipmap_bytes") != nullptr && !read_u64(root, "clipmap_bytes", d.clipmap_bytes)) {
        error = path + ": invalid clipmap_bytes";
        return false;
    }
    if (!read_str(root, "budget_tier", d.budget_tier)) d.budget_tier = d.quality_tier;
    const Value* rows = root.find("rows");
    if (rows == nullptr || rows->type() != Type::Array) { error = path + ": rows is not an array"; return false; }
    for (const Value& item : rows->as_array()) {
        if (item.type() != Type::Object) { error = path + ": a row is not an object"; return false; }
        core::MemoryRow row;
        std::string kind_str;
        const Value* def = item.find("deferred");
        if (!read_str(item, "name", row.name) || !read_str(item, "subsystem", row.subsystem) || !read_str(item, "kind", kind_str) ||
            !parse_kind(kind_str, row.kind) || !read_u64(item, "bytes", row.bytes) || !read_u64(item, "count", row.count) ||
            def == nullptr || def->type() != Type::Bool || !read_u64(item, "transient_reserved", row.transient_reserved) ||
            !read_str(item, "rule", row.rule)) {
            error = path + ": invalid row entry";
            return false;
        }
        row.deferred = def->as_bool();
        if (const Value* texture = item.find("texture"); texture != nullptr) {
            if (texture->type() != Type::Bool) { error = path + ": invalid row entry"; return false; }
            row.texture = texture->as_bool();
        }
        d.rows.push_back(std::move(row));
    }
    out = std::move(d);
    return true;
}

struct CheckOutcome {
    int code = 0;  // 0 pass, 1 over budget or uncounted backend, 2 refused/mismatch/headless
    std::string message;
    MemoryBudget budget;
    std::uint64_t excess_bytes = 0;
    std::vector<const core::MemoryRow*> top_owners;
};

CheckOutcome evaluate_check(const MemoryDoc& d, std::string_view want_tier, std::uint32_t want_w, std::uint32_t want_h,
                            bool has_frames, std::uint64_t want_frames, std::string_view want_backend) {
    CheckOutcome res;
    if (is_headless_backend(d.backend)) {
        res.code = 2;
        res.message = "cannot check memory budget: headless, server or null report has no graphics device";
        return res;
    }
    if (!want_backend.empty() && d.backend != want_backend) {
        res.code = 2;
        res.message = "report backend is " + d.backend + ", expected " + std::string(want_backend);
        return res;
    }
    if (!want_tier.empty() && d.quality_tier != want_tier) {
        res.code = 2;
        res.message = "report quality_tier is " + (d.quality_tier.empty() ? std::string("(none)") : d.quality_tier) + ", expected " + std::string(want_tier);
        return res;
    }
    if (want_w != 0 && want_h != 0 && (d.width != want_w || d.height != want_h)) {
        res.code = 2;
        res.message = "report size is " + std::to_string(d.width) + "x" + std::to_string(d.height) + ", expected " + std::to_string(want_w) + "x" + std::to_string(want_h);
        return res;
    }
    if (has_frames && d.frames < want_frames) {
        res.code = 2;
        res.message = "report has " + std::to_string(d.frames) + " frames, expected at least " + std::to_string(want_frames);
        return res;
    }
    const std::string_view tier_key = !d.budget_tier.empty() ? std::string_view(d.budget_tier) : std::string_view(d.quality_tier);
    res.budget = memory_budget(tier_key, d.width, d.height, d.dynamic_gi);
    if (res.budget.total == 0 || d.width == 0 || d.height == 0) {
        res.code = 2;
        res.message = "cannot resolve memory budget for tier " + (tier_key.empty() ? std::string("(none)") : std::string(tier_key)) + " at " + std::to_string(d.width) + "x" + std::to_string(d.height);
        return res;
    }
    if (d.heap_source == "unknown" || d.device_source == "none" || d.device_source.empty()) {
        res.code = 1;
        res.message = "engine-owned memory is not counted on this backend (heap_source=" + d.heap_source + ", device_source=" + d.device_source + ")";
        return res;
    }
    const std::uint64_t owned = d.heap_bytes + d.committed_bytes + d.device_bytes;
    char gi_suffix[64] = "";
    if (res.budget.clipmap_adder != 0) std::snprintf(gi_suffix, sizeof gi_suffix, " + %" PRIu64 " MiB GI", res.budget.clipmap_adder >> 20);
    char buf[384];
    if (owned <= res.budget.total) {
        std::snprintf(buf, sizeof buf, "ok: engine-owned %.2f MiB (%" PRIu64 " B) <= budget %.2f MiB (%" PRIu64 " MiB + %" PRIu64 " B/px * %ux%u%s)",
                      mib(owned), owned, mib(res.budget.total), res.budget.fixed >> 20, res.budget.per_pixel, d.width, d.height, gi_suffix);
        res.code = 0;
        res.message = buf;
        return res;
    }
    res.code = 1;
    res.excess_bytes = owned - res.budget.total;
    std::snprintf(buf, sizeof buf, "FAIL: engine-owned %.2f MiB (%" PRIu64 " B) exceeds budget %.2f MiB (%" PRIu64 " MiB + %" PRIu64 " B/px * %ux%u%s) by %.2f MiB (%" PRIu64 " B)",
                  mib(owned), owned, mib(res.budget.total), res.budget.fixed >> 20, res.budget.per_pixel, d.width, d.height, gi_suffix, mib(res.excess_bytes), res.excess_bytes);
    res.message = buf;
    std::vector<const core::MemoryRow*> ranked;
    for (const core::MemoryRow& row : d.rows)
        if (row.kind == core::MemoryKind::Heap || row.kind == core::MemoryKind::Committed || row.kind == core::MemoryKind::Device) ranked.push_back(&row);
    std::sort(ranked.begin(), ranked.end(), [](const core::MemoryRow* a, const core::MemoryRow* b) {
        if (a->bytes != b->bytes) return a->bytes > b->bytes;
        return a->name < b->name;
    });
    if (ranked.size() > 10) ranked.resize(10);
    res.top_owners = std::move(ranked);
    return res;
}

// A device's textures and buffers of one name are two rows: the table says which is which.
std::string kind_text(const core::MemoryRow& row) {
    if (row.kind == core::MemoryKind::Device && row.subsystem == "rhi") return row.texture ? "texture" : "buffer";
    return std::string(core::memory_kind_name(row.kind));
}

void print_table(const MemoryDoc& d, const CheckOutcome* check) {
    std::printf("memory report (%s): backend %s, tier %s, size %ux%u, frames %" PRIu64 "\n",
                std::string(kFormat).c_str(), d.backend.c_str(), d.quality_tier.empty() ? "none" : d.quality_tier.c_str(), d.width, d.height, d.frames);
    std::printf("  heap in use:      %8.2f MiB  (%s)\n", mib(d.heap_bytes), d.heap_source.c_str());
    std::printf("  committed pages:  %8.2f MiB\n", mib(d.committed_bytes));
    std::printf("  device allocated: %8.2f MiB  (%s)\n", mib(d.device_bytes), d.device_source.c_str());
    std::printf("  engine-owned:     %8.2f MiB", mib(d.engine_owned_bytes));
    if (d.budget_bytes != 0) std::printf("  (budget %.2f MiB)", mib(d.budget_bytes));
    std::printf("\n");
    std::printf("  footprint:        %8.2f MiB", mib(d.footprint_bytes));
    if (d.footprint_budget_bytes != 0) std::printf("  (budget %.2f MiB)", mib(d.footprint_budget_bytes));
    std::printf("\n");
    std::printf("  dynamic GI:       %s (clipmap %.2f MiB)\n", d.dynamic_gi ? "on" : "off", mib(d.clipmap_bytes));
    std::printf("\n%-34s %-12s %-8s %10s %6s %-8s %s\n", "name", "subsystem", "kind", "MiB", "count", "state", "rule");
    for (const core::MemoryRow& row : d.rows) {
        const char* state = row.deferred ? "deferred" : row.transient_reserved != 0 ? "lazy" : "live";
        std::printf("%-34s %-12s %-8s %10.2f %6" PRIu64 " %-8s %s\n",
                    row.name.c_str(), row.subsystem.empty() ? "-" : row.subsystem.c_str(),
                    kind_text(row).c_str(), mib(row.bytes), row.count, state, row.rule.c_str());
    }
    if (check != nullptr) {
        std::printf("\n%s\n", check->message.c_str());
        if (!check->top_owners.empty()) {
            std::printf("top owners:\n");
            for (const core::MemoryRow* owner : check->top_owners) {
                std::printf("  %8.2f MiB  %-32s (%s, %s%s)\n", mib(owner->bytes), owner->name.c_str(),
                            owner->subsystem.empty() ? "-" : owner->subsystem.c_str(),
                            kind_text(*owner).c_str(), owner->deferred ? ", deferred" : "");
            }
        }
    }
}

void print_json(const MemoryDoc& d, const CheckOutcome* check) {
    Value doc = doc_to_json(d);
    if (check != nullptr) {
        Object ck;
        ck.emplace_back("ok", Value(check->code == 0));
        ck.emplace_back("code", Value(static_cast<std::int64_t>(check->code)));
        ck.emplace_back("message", Value(check->message));
        ck.emplace_back("budget_bytes", Value(static_cast<std::int64_t>(check->budget.total)));
        ck.emplace_back("excess_bytes", Value(static_cast<std::int64_t>(check->excess_bytes)));
        Array tops;
        for (const core::MemoryRow* owner : check->top_owners) {
            Object to;
            to.emplace_back("name", Value(owner->name));
            to.emplace_back("subsystem", Value(owner->subsystem));
            to.emplace_back("kind", Value(std::string(core::memory_kind_name(owner->kind))));
            to.emplace_back("bytes", Value(static_cast<std::int64_t>(owner->bytes)));
            to.emplace_back("deferred", Value(owner->deferred));
            to.emplace_back("texture", Value(owner->texture));
            tops.emplace_back(std::move(to));
        }
        ck.emplace_back("top_owners", Value(std::move(tops)));
        doc.set("check", Value(std::move(ck)));
    }
    std::printf("%s\n", core::json::write(doc).c_str());
}

void print_error(bool json, int code, const std::string& message) {
    if (json) {
        Object err;
        err.emplace_back("code", Value(static_cast<std::int64_t>(code)));
        err.emplace_back("message", Value(message));
        Object root;
        root.emplace_back("error", Value(std::move(err)));
        std::printf("%s\n", core::json::write(Value(std::move(root))).c_str());
    } else {
        std::printf("%s\n", message.c_str());
    }
}

int cmd_memory(std::span<const std::string_view> args) {
    std::string project, report_path, tier, backend;
    std::uint32_t width = 0, height = 0;
    std::uint64_t frames = 0;
    bool has_frames = false, check = false, json = false;
    for (const std::string_view a : args) if (a == "--json") json = true;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const std::string_view a = args[i];
        const bool has = i + 1 < args.size();
        if (a == "--json") continue;
        else if (a == "--check") check = true;
        else if (a == "--report") {
            if (!has) { print_error(json, 2, "report option takes a file path"); return 2; }
            report_path = std::string(args[++i]);
        } else if (a == "--tier") {
            if (!has) { print_error(json, 2, "tier option takes a tier name"); return 2; }
            tier = std::string(args[++i]);
        } else if (a == "--size") {
            if (!has || !parse_size(args[++i], width, height)) { print_error(json, 2, "size option takes WxH above 0"); return 2; }
        } else if (a == "--frames") {
            if (!has || !parse_uint(args[++i], frames) || frames == 0) { print_error(json, 2, "frames option takes a count above 0"); return 2; }
            has_frames = true;
        } else if (a == "--backend") {
            if (!has) { print_error(json, 2, "backend option takes a backend name"); return 2; }
            backend = std::string(args[++i]);
        } else if (!a.starts_with("--") && project.empty()) {
            project = std::string(a);
        } else {
            print_error(json, 2, "unknown argument " + std::string(a));
            return 2;
        }
    }
    if (!project.empty() && !report_path.empty()) {
        print_error(json, 2, "give either a project folder or a report file, not both");
        return 2;
    }

    MemoryDoc doc;
    if (!report_path.empty()) {
        std::string err;
        if (!parse_doc_file(report_path, doc, err)) { print_error(json, 2, err); return 2; }
    } else if (!project.empty()) {
        Options o;
        o.project = project;
        o.development = true;
        o.window = false;
        o.high_dpi = false;
        o.fixed_hz = 60;
        o.frames = has_frames ? frames : 60;
        o.tier = tier;
        o.width = width;
        o.height = height;
        if (!backend.empty()) {
            if (backend == "null" || backend == "none") {
                o.headless = true;
            } else {
                rhi::Backend b = rhi::Backend::Null;
                if (!rhi::parse_backend(backend, b)) { print_error(json, 2, "unknown backend " + backend); return 2; }
                o.backend = backend;
            }
        }
        std::string own, err;
        if (!scripting::project_code_assembly(o.project, own, err, false)) { print_error(json, 2, err); return 2; }
        if (!own.empty()) o.assemblies.push_back(std::move(own));
        Report r;
        const int rc = run(o, &r);
        if (rc != 0) {
            if (!r.failure.empty()) print_error(json, rc, r.failure);
            return rc;
        }
        doc = doc_from_report(r);
        if (backend == "null") doc.backend = "null";
    } else {
        if (check) { print_error(json, 2, "cannot check memory budget without a project or report"); return 2; }
        doc = doc_from_process();
    }

    CheckOutcome outcome;
    const CheckOutcome* check_ptr = nullptr;
    if (check) {
        outcome = evaluate_check(doc, tier, width, height, has_frames, frames, backend);
        check_ptr = &outcome;
    }
    if (json) print_json(doc, check_ptr);
    else print_table(doc, check_ptr);
    return check ? outcome.code : 0;
}

}  // namespace

namespace detail {

core::json::Value memory_report_json(const Report& report) {
    return doc_to_json(doc_from_report(report));
}

}  // namespace detail
}  // namespace jage::player

JAGE_COMMAND("memory", "player", "print the engine-owned memory table of this process, an offscreen project run or a --memory report, and check it against the tier's budget",
             "[<project> | --report <json>] [--tier low|deck|medium|high|<one of the project's>] [--size WxH] [--frames N] [--backend <b>] [--check] [--json]", &jage::player::cmd_memory, Runs,
             {.values = "tier size frames backend", .paths = "report", .flags = "check json"});
