#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "canvas_paint.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/editor/tool_canvas.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace r = jage::rhi;
using Canvas = jage::editor::ToolCanvas;
using jage::test::CanvasPaint;

namespace {

bool said(bool ok, const std::string& error) {
    if (!ok) std::printf("    %s\n", error.c_str());
    return ok;
}

std::unique_ptr<r::Device> device_for(const char* what) {
    if (!jage::test::require_native_backend(what)) return nullptr;
    r::DeviceDesc d;
    d.name = "tool-canvas-test";
    return r::create_device(d);
}

Canvas::Desc desc(std::uint32_t width, std::uint32_t height, r::Format format) {
    Canvas::Desc d;
    d.width = width;
    d.height = height;
    d.maps.resize(1);
    d.maps[0].format = format;
    return d;
}

void once(r::Device& device, const std::function<void(r::CommandList&)>& record) {
    r::CommandList* const list = device.create_command_list(r::QueueType::Graphics, "tool-canvas-test");
    list->begin();
    record(*list);
    list->end();
    r::CommandList* const lists[] = {list};
    device.wait(r::QueueType::Graphics, device.submit(r::QueueType::Graphics, lists));
    device.destroy_command_list(list);
}

// One level of the canvas's first map, rows without padding.
std::vector<std::uint8_t> level_of(r::Device& device, const Canvas& canvas, std::uint32_t level, std::uint32_t texel) {
    const std::uint32_t width = std::max(1u, canvas.width() >> level), height = std::max(1u, canvas.height() >> level), pitch = r::texture_copy_pitch(width * texel);
    r::BufferDesc d;
    d.size = std::uint64_t{pitch} * height;
    d.memory = r::MemoryKind::Readback;
    d.usage = r::BufferUsage::CopyDest;
    d.name = "tool-canvas-test";
    const r::BufferHandle to = device.create_buffer(d);
    once(device, [&](r::CommandList& list) {
        const r::TextureBarrier in[] = {{canvas.texture(0), r::ResourceState::ShaderRead, r::ResourceState::CopySource, {level, 1}}}, out[] = {{canvas.texture(0), r::ResourceState::CopySource, r::ResourceState::ShaderRead, {level, 1}}};
        list.barrier(in, {});
        list.copy_texture_to_buffer(canvas.texture(0), {level, 0, 0, 0, 0, width, height, 1}, to, 0, pitch);
        list.barrier(out, {});
    });
    std::vector<std::uint8_t> bytes(std::size_t{width} * height * texel);
    const auto* const from = static_cast<const std::uint8_t*>(device.map(to));
    for (std::uint32_t y = 0; y < height; ++y) std::copy_n(from + std::size_t{y} * pitch, std::size_t{width} * texel, bytes.data() + std::size_t{y} * width * texel);
    device.unmap(to);
    device.destroy(to);
    return bytes;
}

// A format's channels as numbers in the steps it stores, and its light.
struct Kind {
    r::Format format;
    std::uint32_t channels, bytes;  // of one channel
    bool half = false;
};
constexpr Kind kKinds[] = {{r::Format::R8Unorm, 1, 1}, {r::Format::RG8Unorm, 2, 1}, {r::Format::RGBA8Unorm, 4, 1}, {r::Format::RGBA8Srgb, 4, 1},
                           {r::Format::R16Unorm, 1, 2}, {r::Format::RGBA16Unorm, 4, 2}, {r::Format::R16Float, 1, 2, true}, {r::Format::RGBA16Float, 4, 2, true}};
double half_of(std::uint32_t bits) { return std::ldexp(static_cast<double>((bits & 1023u) | 1024u), static_cast<int>((bits >> 10) & 31u) - 25); }  // none below 2^-14 here
double steps(const Kind& k) { return k.bytes == 1 ? 255 : k.half ? 1024 : 65535; }
double stored(const Kind& k, const std::uint8_t* at) {
    const std::uint32_t bits = k.bytes == 1 ? at[0] : at[0] | (static_cast<std::uint32_t>(at[1]) << 8);
    return k.half ? half_of(bits) : bits / steps(k);
}
bool curved(const Kind& k, std::uint32_t channel) { return k.format == r::Format::RGBA8Srgb && channel < 3; }
double light(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }
double curve(double v) { return v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1 / 2.4) - 0.055; }

}  // namespace

// Every level of a 4,096 map is marked first: after the stroke only what lies under its tile has changed.
JAGE_TEST(tool_canvas, a_stroke_makes_the_mips_of_its_tile_alone) {
    const auto device = device_for("the canvas");
    if (device == nullptr) return;
    std::string error;
    const auto canvas = Canvas::create(*device, desc(4096, 4096, r::Format::RGBA8Unorm), error);
    JAGE_CHECK(canvas != nullptr);
    if (canvas == nullptr) { std::printf("    %s\n", error.c_str()); return; }
    CanvasPaint paint(*device);
    once(*device, [&](r::CommandList& list) {
        const r::BufferHandle mark = paint.upload(std::uint64_t{2048} * 2048 * 4);
        std::memset(device->map(mark), 77, std::size_t{2048} * 2048 * 4);
        device->unmap(mark);
        const r::TextureBarrier in[] = {{canvas->texture(0), r::ResourceState::ShaderRead, r::ResourceState::CopyDest}}, out[] = {{canvas->texture(0), r::ResourceState::CopyDest, r::ResourceState::ShaderRead}};
        list.barrier(in, {});
        for (std::uint32_t level = 1; level <= 12; ++level) list.copy_buffer_to_texture(mark, 0, r::texture_copy_pitch((4096u >> level) * 4), canvas->texture(0), {level, 0, 0, 0, 0, 4096u >> level, 4096u >> level, 1});
        list.barrier(out, {});
    });
    const Canvas::Tile tile{3, 5};
    JAGE_CHECK(said(canvas->draw(std::span(&tile, 1), paint.stamp(*canvas, {0, 0, 255, 255}, 4), error), error));
    for (std::uint32_t level = 1; level <= 8; ++level) {
        const std::vector<std::uint8_t> bytes = level_of(*device, *canvas, level, 4);
        const std::uint32_t side = 4096u >> level, texels = 256u >> level;
        std::size_t under = 0, beside = 0;
        for (std::uint32_t y = 0; y < side; ++y)
            for (std::uint32_t x = 0; x < side; ++x) {
                const std::uint8_t* const t = bytes.data() + (std::size_t{y} * side + x) * 4;
                if (x / texels == tile.x && y / texels == tile.y) under += t[0] == 0 && t[1] == 0 && t[2] == 255 && t[3] == 255 ? 1 : 0;
                else beside += t[0] == 77 && t[1] == 77 && t[2] == 77 && t[3] == 77 ? 1 : 0;
            }
        JAGE_CHECK(under == std::size_t{texels} * texels && beside == std::size_t{side} * side - std::size_t{texels} * texels);
    }
    // above the tiles a texel is the mean of four of them, and the last one of all
    const std::vector<std::uint8_t> four = level_of(*device, *canvas, 9, 4), last = level_of(*device, *canvas, 12, 4);
    const std::uint8_t* const t = four.data() + (2 * 8 + 1) * 4;
    JAGE_CHECK(std::abs(t[0] - 58) <= 1 && std::abs(t[2] - 122) <= 1 && std::abs(last[0] - 77) <= 1 && std::abs(last[2] - 78) <= 1 && device->gpu_errors() == 0);
}

// An uneven size with tiles cut off at its edges, every format, against the means worked out here.
JAGE_TEST(tool_canvas, the_mips_are_the_mean_of_four_in_every_format) {
    const auto device = device_for("the canvas");
    if (device == nullptr) return;
    for (const Kind& k : kKinds) {
        std::string error;
        const std::uint32_t texel = k.channels * k.bytes;
        const auto canvas = Canvas::create(*device, desc(250, 120, k.format), error);
        if (canvas == nullptr && error.find(r::format_name(k.format)) != std::string::npos && k.bytes == 2) { std::printf("    %s\n", error.c_str()); continue; }
        JAGE_CHECK(canvas != nullptr);
        if (canvas == nullptr) return;
        std::uint32_t width = 250, height = 120, seed = 12345;
        std::vector<std::uint8_t> texels(std::size_t{width} * height * texel);
        for (std::size_t i = 0; i < texels.size(); i += k.bytes) {
            seed = seed * 1664525u + 1013904223u;
            const std::uint32_t bits = k.half ? 0x3800u + ((seed >> 16) & 1023u) : seed >> 16;
            for (std::uint32_t b = 0; b < k.bytes; ++b) texels[i + b] = static_cast<std::uint8_t>(bits >> (8 * b));
        }
        std::vector<double> means;
        for (std::size_t i = 0; i < texels.size(); i += k.bytes) {
            const double v = stored(k, texels.data() + i);
            means.push_back(curved(k, static_cast<std::uint32_t>(i / k.bytes % k.channels)) ? light(v) : v);
        }
        CanvasPaint paint(*device);
        JAGE_CHECK(said(canvas->draw(canvas->all_tiles(), paint.stamp(*canvas, texels, texel), error), error));
        double worst = 0;
        for (std::uint32_t level = 1; level < 8; ++level) {
            const std::uint32_t w = std::max(1u, width / 2), h = std::max(1u, height / 2);
            std::vector<double> next(std::size_t{w} * h * k.channels);
            for (std::uint32_t y = 0; y < h; ++y)
                for (std::uint32_t x = 0; x < w; ++x)
                    for (std::uint32_t c = 0; c < k.channels; ++c) {
                        const auto at = [&](std::uint32_t px, std::uint32_t py) { return means[(std::size_t{std::min(py, height - 1)} * width + std::min(px, width - 1)) * k.channels + c]; };
                        next[(std::size_t{y} * w + x) * k.channels + c] = (at(2 * x, 2 * y) + at(2 * x + 1, 2 * y) + at(2 * x, 2 * y + 1) + at(2 * x + 1, 2 * y + 1)) / 4;
                    }
            means = std::move(next);
            width = w;
            height = h;
            const std::vector<std::uint8_t> made = level_of(*device, *canvas, level, texel);
            for (std::size_t i = 0; i < means.size(); ++i) {
                const double v = curved(k, static_cast<std::uint32_t>(i % k.channels)) ? curve(means[i]) : means[i];
                worst = std::max(worst, std::abs(stored(k, made.data() + i * k.bytes) - v) * steps(k));
            }
        }
        if (worst > 2) std::printf("    %s: %.2f steps off\n", std::string(r::format_name(k.format)).c_str(), worst);
        JAGE_CHECK(worst <= 2 && device->gpu_errors() == 0);
    }
}

// The card is held back while the canvas is read: the calls come back at once, and the texels in a later frame.
JAGE_TEST(tool_canvas, no_frame_waits_for_the_reading) {
    const auto device = device_for("the canvas");
    if (device == nullptr) return;
    std::string error;
    Canvas::Desc d = desc(600, 300, r::Format::RGBA8Unorm);
    d.maps.push_back({{}, r::Format::R8Unorm, {1, 0, 0, 0}});
    const auto canvas = Canvas::create(*device, std::move(d), error);
    JAGE_CHECK(canvas != nullptr);
    if (canvas == nullptr) return;
    for (const jage::test::HangDeadline deadline; deadline.open() && !canvas->ready();) jage::platform::sleep_ns(1'000'000);
    CanvasPaint paint(*device);
    const Canvas::Tile tiles[] = {{2, 1}, {0, 0}};
    jage::core::reset_frame_load_waits();
    const jage::core::FrameThread frames("the canvas test");
    device->begin_frame();
    const bool held = device->hold_next_submit();
    JAGE_CHECK(said(canvas->draw(tiles, paint.stamp(*canvas, {10, 20, 30, 40}, 4), error), error));
    const std::uint64_t reading = canvas->read(tiles, error);
    std::vector<Canvas::Texels> texels;
    JAGE_CHECK(reading != 0 && (!held || canvas->take(reading, texels) == Canvas::Reading::Waits));
    device->release_held_submit();
    device->end_frame();
    std::uint64_t waits = device->frame_stats().gpu_waits;
    Canvas::Reading state = Canvas::Reading::Waits;
    for (const jage::test::HangDeadline deadline; deadline.open() && state == Canvas::Reading::Waits;) {
        device->begin_frame();
        device->poll_completions();
        state = canvas->take(reading, texels);
        device->end_frame();
        waits += device->frame_stats().gpu_waits;
    }
    JAGE_CHECK(state == Canvas::Reading::Done && texels.size() == 4 && waits == 0 && jage::core::frame_load_waits().count == 0);
    if (texels.size() != 4) return;
    JAGE_CHECK(texels[0].tile == tiles[1] && texels[1].tile == tiles[0] && texels[1].width == 88 && texels[1].height == 44 && texels[1].bytes.size() == 88 * 44 * 4);
    JAGE_CHECK(texels[0].bytes[0] == 10 && texels[1].bytes[87 * 4 + 3] == 40 && texels[3].map == 1 && texels[3].bytes.size() == 88 * 44 && texels[3].bytes.back() == 255);
    JAGE_CHECK(canvas->take(reading, texels) == Canvas::Reading::Failed);
}

// The free memory alone bounds a canvas, and what it holds stands under its name in the memory view.
JAGE_TEST(tool_canvas, the_free_memory_bounds_a_canvas_and_its_bytes_are_counted) {
    const auto device = device_for("the canvas");
    if (device == nullptr) return;
    std::string error;
    const std::uint64_t before = Canvas::held_bytes();
    Canvas::Desc d = desc(2048, 2048, r::Format::RGBA8Srgb);
    const std::uint64_t needs = Canvas::needed_bytes(d);
    d.free = [needs] { return std::optional(needs - 1); };
    JAGE_CHECK(Canvas::create(*device, d, error) == nullptr && error.find("MiB are free") != std::string::npos && Canvas::held_bytes() == before);
    d.free = [needs] { return std::optional(needs); };
    {
        const auto canvas = Canvas::create(*device, d, error);
        JAGE_CHECK(canvas != nullptr && canvas->bytes() == needs && Canvas::held_bytes() == before + needs);
        const std::vector<r::MemoryUse> uses = device->memory_by_name();
        const auto named = std::ranges::find_if(uses, [](const r::MemoryUse& u) { return !u.deferred && u.name == "tool-canvas"; });
        JAGE_CHECK(uses.empty() || (named != uses.end() && named->bytes >= std::uint64_t{2048} * 2048 * 4));
    }
    JAGE_CHECK(Canvas::held_bytes() == before);
}
