#pragma once
// A block-compressed texture whose size is no multiple of its block, every mip uploaded through a buffer and read back block for block.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jage/rhi/rhi.hpp"

namespace jage::rhi::testing {

// False names the format and the mip whose bytes came back different; the caller checks the format is sampled first.
inline bool block_upload_round_trips(Device& dev, Format format, std::uint32_t width, std::uint32_t height, std::string& error) {
    const std::uint32_t bw = format_block_width(format), bh = format_block_height(format);
    std::uint32_t mips = 1;
    while ((std::max(width, height) >> mips) != 0) ++mips;
    TextureDesc td;
    td.width = width; td.height = height; td.mips = mips;
    td.format = format;
    td.usage = TextureUsage::Sampled | TextureUsage::CopyDest | TextureUsage::CopySource;
    td.name = "block-upload";
    const TextureHandle tex = dev.create_texture(td);
    struct Mip { std::uint32_t w, h, columns, rows, pitch; std::uint64_t offset; };
    std::vector<Mip> layout;
    std::uint64_t total = 0;
    for (std::uint32_t m = 0; m < mips; ++m) {
        Mip l{std::max(1u, width >> m), std::max(1u, height >> m), 0, 0, 0, total};
        l.columns = (l.w + bw - 1) / bw; l.rows = (l.h + bh - 1) / bh;
        l.pitch = texture_copy_pitch(l.columns * format_bytes_per_block(format));
        total += static_cast<std::uint64_t>(l.pitch) * l.rows;
        total = (total + 511) & ~std::uint64_t{511};
        layout.push_back(l);
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(total));
    for (std::size_t i = 0; i < bytes.size(); ++i) bytes[i] = static_cast<std::uint8_t>((i * 131u + (i >> 9) * 7u) & 0xFF);
    BufferDesc ub;
    ub.size = total; ub.memory = MemoryKind::Upload; ub.usage = BufferUsage::CopySource; ub.name = "block-upload-source";
    const BufferHandle upload = dev.create_buffer(ub, bytes);
    BufferDesc rb;
    rb.size = total; rb.memory = MemoryKind::Readback; rb.usage = BufferUsage::CopyDest; rb.name = "block-upload-readback";
    const BufferHandle readback = dev.create_buffer(rb);
    dev.begin_frame();
    CommandList* cl = dev.create_command_list(QueueType::Graphics, "block-upload");
    cl->begin();
    const TextureBarrier to_dest[] = {{tex, ResourceState::Common, ResourceState::CopyDest}};
    cl->barrier(to_dest, {});
    for (std::uint32_t m = 0; m < mips; ++m) {
        TextureRegion region;
        region.mip = m;
        cl->copy_buffer_to_texture(upload, layout[m].offset, layout[m].pitch, tex, region);
    }
    const TextureBarrier to_source[] = {{tex, ResourceState::CopyDest, ResourceState::CopySource}};
    cl->barrier(to_source, {});
    for (std::uint32_t m = 0; m < mips; ++m) {
        TextureRegion region;
        region.mip = m;
        cl->copy_texture_to_buffer(tex, region, readback, layout[m].offset, layout[m].pitch);
    }
    cl->end();
    CommandList* lists[] = {cl};
    dev.wait(QueueType::Graphics, dev.submit(QueueType::Graphics, lists));
    const auto* back = static_cast<const std::uint8_t*>(dev.map(readback));
    error.clear();
    if (back == nullptr) error = "the readback did not map";
    for (std::uint32_t m = 0; m < mips && error.empty(); ++m) {
        const Mip& l = layout[m];
        for (std::uint32_t row = 0; row < l.rows && error.empty(); ++row) {
            const std::uint64_t at = l.offset + static_cast<std::uint64_t>(row) * l.pitch;
            if (std::memcmp(back + at, bytes.data() + at, static_cast<std::size_t>(l.columns) * format_bytes_per_block(format)) != 0)
                error = std::string(format_name(format)) + " mip " + std::to_string(m) + " (" + std::to_string(l.w) + "x" + std::to_string(l.h) + ") block row " + std::to_string(row) + " differs";
        }
    }
    dev.unmap(readback);
    dev.end_frame();
    dev.wait_idle();
    dev.destroy_command_list(cl);
    dev.destroy(upload);
    dev.destroy(readback);
    dev.destroy(tex);
    std::printf("    %s %ux%u, %u mips: %s\n", std::string(format_name(format)).c_str(), width, height, mips, error.empty() ? "every block back" : error.c_str());
    return error.empty();
}

}  // namespace jage::rhi::testing
