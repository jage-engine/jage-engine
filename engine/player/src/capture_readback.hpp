#pragma once
#include <cstring>
#include <vector>

#include "jage/rhi/rhi.hpp"

namespace jage::player::detail {

struct CaptureReadback {
    rhi::LateReadback read;

    bool pending(const rhi::Device& device) const noexcept { return read.open(device); }

    bool unpack(rhi::Device& device, rhi::BufferHandle buffer, std::uint32_t w, std::uint32_t h, std::uint32_t q, rhi::Format fmt, std::vector<std::uint8_t>& out) {
        if (!read.ready(device)) return false;
        const std::uint32_t iw = q % 2 == 1 ? h : w, ih = q % 2 == 1 ? w : h;
        const std::uint32_t row = iw * 4, pitch = rhi::texture_copy_pitch(row);
        std::vector<std::uint8_t> turned(static_cast<std::size_t>(row) * ih);
        if (const auto* mapped = static_cast<const std::uint8_t*>(device.map(buffer))) {
            for (std::uint32_t y = 0; y < ih; ++y) std::memcpy(turned.data() + static_cast<std::size_t>(y) * row, mapped + static_cast<std::size_t>(y) * pitch, row);
            device.unmap(buffer);
        } else return false;
        const bool bgra = fmt == rhi::Format::BGRA8Unorm || fmt == rhi::Format::BGRA8Srgb;
        out.resize(static_cast<std::size_t>(w) * h * 4);
        for (std::uint32_t y = 0; y < h; ++y)
            for (std::uint32_t x = 0; x < w; ++x) {
                // where upright (x, y) lies in an image turned q quarter turns clockwise
                const std::uint32_t sx = q == 1 ? h - 1 - y : q == 2 ? w - 1 - x : q == 3 ? y : x;
                const std::uint32_t sy = q == 1 ? x : q == 2 ? h - 1 - y : q == 3 ? w - 1 - x : y;
                const std::uint8_t* src = turned.data() + (static_cast<std::size_t>(sy) * iw + sx) * 4;
                std::uint8_t* dst = out.data() + (static_cast<std::size_t>(y) * w + x) * 4;
                dst[0] = src[bgra ? 2 : 0];
                dst[1] = src[1];
                dst[2] = src[bgra ? 0 : 2];
                dst[3] = 255;
            }
        return true;
    }
};

}  // namespace jage::player::detail
