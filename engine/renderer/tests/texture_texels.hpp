#pragma once
// What a texture on the device holds, for the tests of the loaders.
#include <cstddef>
#include <cstdint>
#include <vector>

#include "jage/rhi/rhi.hpp"

namespace jage::renderer_test {

// One level of a colour texture every shader reads, as tight rows.
inline std::vector<std::uint8_t> texels(rhi::Device& dev, rhi::TextureHandle texture, std::uint32_t mip, std::uint32_t width, std::uint32_t height) {
    const std::uint32_t pitch = rhi::texture_copy_pitch(width * 4);
    rhi::BufferDesc bd;
    bd.size = std::uint64_t{pitch} * height;
    bd.memory = rhi::MemoryKind::Readback;
    bd.usage = rhi::BufferUsage::CopyDest;
    const rhi::BufferHandle buffer = dev.create_buffer(bd);
    rhi::CommandList* cl = dev.create_command_list(rhi::QueueType::Graphics, "loaded-readback");
    cl->begin();
    const rhi::TextureBarrier to_copy[] = {{texture, rhi::ResourceState::ShaderRead, rhi::ResourceState::CopySource}}, back[] = {{texture, rhi::ResourceState::CopySource, rhi::ResourceState::ShaderRead}};
    cl->barrier(to_copy, {});
    rhi::TextureRegion region;
    region.mip = mip;
    cl->copy_texture_to_buffer(texture, region, buffer, 0, pitch);
    cl->barrier(back, {});
    cl->end();
    rhi::CommandList* lists[] = {cl};
    dev.wait(rhi::QueueType::Graphics, dev.submit(rhi::QueueType::Graphics, lists));
    dev.destroy_command_list(cl);
    std::vector<std::uint8_t> out;
    const auto* p = static_cast<const std::uint8_t*>(dev.map(buffer));
    for (std::uint32_t y = 0; p != nullptr && y < height; ++y) out.insert(out.end(), p + std::size_t{y} * pitch, p + std::size_t{y} * pitch + width * 4u);
    dev.destroy(buffer);
    return out;
}

}  // namespace jage::renderer_test
