#pragma once
#include <algorithm>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/memory.hpp"

namespace jage::editor {

class Session;
// The process's report with the lists of both views' renderers counted now, whether they draw or stand still.
[[nodiscard]] core::MemoryReport editor_memory_report(Session& s);

inline constexpr std::size_t kNamedDeviceRows = 16;
inline constexpr std::string_view kUnnamedArea = "Not named yet", kMappedArea = "Mapped files", kReservedArea = "Freed, kept by the system";
struct ProfileDeviceKind { std::string_view prefix, rest; };
inline constexpr ProfileDeviceKind kDeviceKinds[] = {{"GPU buffer: ", "GPU: other buffers"}, {"GPU texture: ", "GPU: other textures"}};

// Who a pool's bytes belong to in the profiler's memory track (manual 14, "Memory by area").
[[nodiscard]] inline std::string profile_memory_area(const core::MemoryRow& row) {
    static constexpr std::pair<std::string_view, std::string_view> kPools[] = {
        {"asset-index", "Asset index"}, {"assets-prepared", "Assets waiting for their upload"}, {"graph-materials", "Shader graphs"}, {"heap-kept", kReservedArea},
        {"mesh-geometry", "Meshes in memory"}, {"physics-blocks", "Physics"}, {"renderer-lists", "Rendering lists"}, {"terrain-tiles", "Terrain"},
    };
    static constexpr std::pair<std::string_view, std::string_view> kSubsystems[] = {{"audio", "Audio"}, {"build", "Packages"}, {"ecs", "World and objects"}, {"scripting", "Scripting"}, {"ui", "Interface"}};
    if (row.kind == core::MemoryKind::Mapped) return std::string(kMappedArea);
    if (row.kind == core::MemoryKind::Managed) return "Managed";
    if (row.subsystem.empty()) return row.kind == core::MemoryKind::Device ? std::string("GPU: named by no resource") : std::string(kUnnamedArea);
    if (row.name.starts_with("profiler-")) return "Profiler";
    for (const auto& [name, area] : kPools) if (row.name == name) return std::string(area);
    for (const auto& [name, area] : kSubsystems) if (row.subsystem == name) return std::string(area);
    return row.subsystem;
}

// The areas of a report: every pool by its owner, the largest device resources by their names over all renderers, the rest of each kind in one row.
[[nodiscard]] inline std::vector<std::pair<std::string, std::uint64_t>> profile_memory_areas(const core::MemoryReport& report) {
    std::vector<std::pair<std::string, std::uint64_t>> areas, device;
    const auto add = [](std::vector<std::pair<std::string, std::uint64_t>>& to, std::string name, std::uint64_t bytes) {
        const auto it = std::find_if(to.begin(), to.end(), [&](const auto& a) { return a.first == name; });
        if (it != to.end()) it->second += bytes;
        else to.emplace_back(std::move(name), bytes);
    };
    for (const core::MemoryRow& row : report.rows) {
        if (row.bytes == 0) continue;
        if (row.kind == core::MemoryKind::Device && !row.subsystem.empty()) add(device, std::string(kDeviceKinds[row.texture ? 1 : 0].prefix) + row.name, row.bytes);
        else add(areas, profile_memory_area(row), row.bytes);
    }
    std::stable_sort(device.begin(), device.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    for (std::size_t i = 0; i < device.size(); ++i) {
        if (i < kNamedDeviceRows) areas.push_back(std::move(device[i]));
        else add(areas, std::string(kDeviceKinds[device[i].first.starts_with(kDeviceKinds[1].prefix) ? 1 : 0].rest), device[i].second);
    }
    return areas;
}

// What the areas are parts of: the footprint, and a card's own memory beside it.
[[nodiscard]] inline std::uint64_t profile_memory_total(const core::MemoryReport& report) noexcept {
    if (report.footprint == 0) return report.engine_owned();
    return report.footprint + (report.device_memory_model == core::DeviceMemoryModel::SeparateDeviceMemory ? report.device_allocated : 0);
}

using ProfileAreas = std::map<std::string, std::int64_t>;

// The areas a sample's total is divided among, each with its owner's own figure. File mappings and address space the allocator only keeps
// reserved stand beside them, and the unnamed rest is never less than the heap the report itself names nobody for.
[[nodiscard]] inline ProfileAreas profile_memory_divided(ProfileAreas pools, std::int64_t total) {
    for (const std::string_view beside : {kMappedArea, kReservedArea, std::string_view("Streaming (included)")}) pools.erase(std::string(beside));
    if (auto managed = pools.extract("Managed"); !managed.empty()) pools["C# objects"] = managed.mapped();
    std::int64_t unnamed = 0, named = 0;
    if (const auto rest = pools.extract(std::string(kUnnamedArea)); !rest.empty()) unnamed = rest.mapped();
    for (const auto& [area, bytes] : pools) named += bytes;
    pools[std::string(kUnnamedArea)] = std::max(unnamed, total - named);
    return pools;
}

struct ProfileAreaRow { std::string area; std::int64_t bytes = 0; std::optional<std::int64_t> change; };

// The later sample's areas and what each changed. A device resource among the largest at one end only stands in its kind's rest at the other:
// it has no change of its own, and the rest's change holds it.
[[nodiscard]] inline std::vector<ProfileAreaRow> profile_memory_changes(const ProfileAreas& before, const ProfileAreas& after) {
    ProfileAreas from = before, to = after;
    std::vector<std::string_view> unknown;
    for (const auto& [prefix, rest] : kDeviceKinds) {
        const std::string other(rest);
        const bool rest_before = before.contains(other), rest_after = after.contains(other);
        for (const auto& [area, bytes] : after) {
            if (!rest_before || !area.starts_with(prefix) || before.contains(area)) continue;
            unknown.push_back(area);
            from[other] -= bytes;
        }
        for (const auto& [area, bytes] : before) {
            if (!rest_after || !area.starts_with(prefix) || after.contains(area)) continue;
            from[other] += bytes;
            from.erase(area);
        }
    }
    for (const auto& [area, bytes] : from) to.try_emplace(area, 0);
    std::vector<ProfileAreaRow> rows;
    for (const auto& [area, bytes] : to) {
        ProfileAreaRow& row = rows.emplace_back(ProfileAreaRow{area, bytes, std::nullopt});
        if (std::find(unknown.begin(), unknown.end(), area) != unknown.end()) continue;
        const auto was = from.find(area);
        row.change = bytes - (was != from.end() ? was->second : 0);
    }
    return rows;
}

}  // namespace jage::editor
