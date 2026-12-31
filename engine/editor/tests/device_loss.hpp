#pragma once
#include <cstdio>

#include "jage/editor/app.hpp"
#include "jage/rhi/rhi.hpp"
#if defined(__APPLE__)
#include "../../rhi/src/metal/metal_faults.hpp"
#elif defined(_WIN32)
#include "../../rhi/src/d3d12/d3d12_faults.hpp"
#elif defined(__linux__) && !defined(__ANDROID__)
#include "../../rhi/src/vulkan/vulkan_faults.hpp"
#endif

// The editor's own device lost on its next submit, without the GPU's part: false where the backend has no such fault.
inline bool lose_device(jage::editor::EditorApp& app) {
    jage::rhi::Device* device = app.device();
    if (device == nullptr) return false;
    switch (device->capabilities().backend) {
#if defined(__APPLE__)
        case jage::rhi::Backend::Metal: jage::rhi::metal_faults::fail_list_submits(1, jage::rhi::metal_faults::ListFailure::SubmissionsIgnored); break;
#endif
#if defined(_WIN32)
        case jage::rhi::Backend::D3D12: jage::rhi::d3d12_faults::remove_at_submit(1); break;
#endif
#if defined(__linux__) && !defined(__ANDROID__)
        case jage::rhi::Backend::Vulkan: jage::rhi::vulkan_faults::lose_device_at_next_submit(); break;
#endif
        default: std::printf("    no injected loss on this backend: skipped\n"); return false;
    }
    device->wait(jage::rhi::QueueType::Graphics, device->submit(jage::rhi::QueueType::Graphics, {}));
    return true;
}
