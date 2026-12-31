#pragma once
// The Direct3D 12 runtime a Windows executable ships in D3D12\ and the Windows releases whose loader takes it (manual 08, "The Direct3D 12 runtime").
#include <cstdint>
#include <string>
#include <string_view>

namespace jage::rhi::d3d12_runtime {

// the pinned D3D12Core.dll's own D3D12SDKVersion (cmake/JageD3D12Agility.cmake); build.windows_player compares the two
inline constexpr std::uint32_t kSdkVersion = 621;
inline constexpr const char* kSdkPath = ".\\D3D12\\";

struct PipelineRuntime {
    std::uint32_t sdk = 0;
    std::uint64_t loader = 0, core = 0, warp = 0;
    bool debug = false, gpu_validation = false;

    [[nodiscard]] std::string driver_key(const std::string& driver) const {
        return driver + " sdk " + std::to_string(sdk) + " loader " + std::to_string(loader)
             + " core " + std::to_string(core) + " warp " + std::to_string(warp)
             + (debug ? " debug" : " retail") + (gpu_validation ? " gpu-validation" : "");
    }
};

// Empty when the loader of Windows build <build>.<revision> takes the runtime of D3D12SDKPath, else what the machine lacks.
inline std::string loader_shortfall(std::uint32_t build, std::uint32_t revision) {
    bool takes = false;
    if (build == 18363) takes = revision >= 1350;
    else if (build == 19041 || build == 19042) takes = revision >= 789;
    else takes = build > 19042;
    if (takes) return {};
    return "this Windows (build " + std::to_string(build) + "." + std::to_string(revision) +
           ") cannot load the Direct3D 12 runtime the game ships: it needs Windows 10 version 1909 at build 18363.1350 or later, or Windows 10 version 2004 or later at build 19041.789 or later; "
           "Windows Update installs them";
}

// How this program gets the debug layer: beside its own runtime when it brings one, else from Windows.
inline std::string layer_help(bool own_runtime) {
    return own_runtime ? "use the jage of an engine's build tree, which has the layer of its own Direct3D 12 runtime," : "install Graphics Tools (Settings, Optional features)";
}

// Why a process gets no device on an adapter again; `probe` names the test-scene probe that lost it, empty outside one.
inline std::string given_up_text(std::string_view probe) {
    if (probe.empty()) return "This process cannot use the D3D12 adapter again because its device still had work on a queue. Restart the program.";
    return "the probe " + std::string(probe) + " lost the graphics device with work still on a queue, and this process gets no other one there. "
           "Look at that probe first; jage test-scene --headless --subsystem <name> runs another subsystem's probes in a process of its own";
}

}  // namespace jage::rhi::d3d12_runtime
