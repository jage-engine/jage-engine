// Compiled into each Windows executable that makes a D3D12 device: the loader reads these two exports of the process's .exe (manual 08, "The Direct3D 12 runtime").
#include "d3d12_runtime.hpp"

extern "C" {
__declspec(dllexport) extern const unsigned int D3D12SDKVersion;
__declspec(dllexport) extern const char* D3D12SDKPath;
const unsigned int D3D12SDKVersion = jage::rhi::d3d12_runtime::kSdkVersion;
const char* D3D12SDKPath = jage::rhi::d3d12_runtime::kSdkPath;
}
