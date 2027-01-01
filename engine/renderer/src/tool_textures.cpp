// source: own, manual 15 "Tool textures"
#include "jage/renderer/tool_textures.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/renderer/streamed_assets.hpp"

namespace jage::renderer {
namespace {

struct Held {
    const ToolTextures* tool = nullptr;
    const rhi::Device* device = nullptr;
    ToolTextures::Shown shown;
};
struct Board {
    std::mutex mutex;
    std::vector<Held> held;  // the later over the earlier
    std::atomic<std::uint64_t> version{0};
    std::uint64_t places = 0;  // the version without what was only drawn into
};
Board& board() {
    static auto* const b = new Board();
    return *b;
}

}  // namespace

ToolTexturePlace ToolTexturePlace::map(const assets::Manifest& manifest, std::string_view path) {
    ToolTexturePlace place;
    const std::string file(path);
    for (Renderer::StoreName& n : texture_store_names(manifest, std::span(&file, 1))) place.names.push_back(std::move(n.key));
    return place;
}

ToolTexturePlace ToolTexturePlace::slot_of(std::uint64_t material, std::string_view slot, std::vector<Value> values) {
    ToolTexturePlace place;
    place.material = material;
    place.slot = slot;
    place.values = std::move(values);
    return place;
}

bool ToolTextures::show(std::span<const Shown> shown, std::string& error) {
    for (const Shown& s : shown) {
        if (!s.place.valid()) { error = "a tool's texture names neither a file of the project nor a material and its slot"; return false; }
        if (!s.texture.valid()) continue;
        if (!device_->alive(s.texture) || device_->bindless_index(s.texture) == rhi::kInvalidBindless || device_->texture_desc(s.texture).type != rhi::TextureType::Texture2D) {
            error = "a tool's texture is a living 2D texture made with rhi::TextureUsage::Bindless";
            return false;
        }
    }
    Board& b = board();
    const std::lock_guard lock(b.mutex);
    bool changed = false;
    for (const Shown& s : shown) {
        const auto at = std::ranges::find_if(b.held, [&](const Held& h) { return h.tool == this && h.shown.place.same_place(s.place); });
        if (at != b.held.end() && at->shown.texture == s.texture && at->shown.place == s.place) continue;
        if (at != b.held.end() && s.texture.valid()) at->shown = s;
        else if (at != b.held.end()) b.held.erase(at);
        else if (s.texture.valid()) b.held.push_back({this, device_, s});
        else continue;
        changed = true;
    }
    if (changed) { ++b.places; b.version.fetch_add(1, std::memory_order_release); }
    return true;
}

void ToolTextures::drawn() {
    Board& b = board();
    const std::lock_guard lock(b.mutex);
    if (std::ranges::any_of(b.held, [this](const Held& h) { return h.tool == this; })) b.version.fetch_add(1, std::memory_order_release);
}

void ToolTextures::let_go() {
    Board& b = board();
    const std::lock_guard lock(b.mutex);
    if (std::erase_if(b.held, [this](const Held& h) { return h.tool == this; }) != 0) { ++b.places; b.version.fetch_add(1, std::memory_order_release); }
}

std::uint64_t tool_textures_version() noexcept { return board().version.load(std::memory_order_acquire); }

ToolTexturesNow tool_textures_now(const rhi::Device& device) {
    Board& b = board();
    const std::lock_guard lock(b.mutex);
    ToolTexturesNow now{b.version.load(std::memory_order_relaxed), b.places, {}, {}};
    for (const Held& h : b.held) {
        if (h.device == &device) now.shown.push_back(h.shown);
        if (h.shown.place.material != 0) now.slots[h.shown.place.material][h.shown.place.slot] = {tool_slot_key(h.shown.place), h.shown.place.values};
    }
    return now;
}

std::uint64_t tool_texture_bytes(const rhi::TextureDesc& desc) noexcept {
    const std::uint32_t bw = rhi::format_block_width(desc.format), bh = rhi::format_block_height(desc.format);
    std::uint64_t bytes = 0;
    for (std::uint32_t m = 0; m < desc.mips; ++m)
        bytes += std::uint64_t{(std::max(1u, desc.width >> m) + bw - 1) / bw} * ((std::max(1u, desc.height >> m) + bh - 1) / bh) * rhi::format_bytes_per_block(desc.format);
    return bytes;
}

std::string tool_slot_key(const ToolTexturePlace& place) {
    char id[24];
    std::snprintf(id, sizeof id, "%016llx", static_cast<unsigned long long>(place.material));
    return "tool:" + std::string(id) + ":" + place.slot;
}

ToolTexturePlace tool_slot_place(const std::string& key) {
    constexpr std::size_t kId = 5, kSlot = kId + 16 + 1;
    return key.size() < kSlot ? ToolTexturePlace{} : ToolTexturePlace::slot_of(std::strtoull(key.substr(kId, 16).c_str(), nullptr, 16), key.substr(kSlot));
}

}  // namespace jage::renderer
