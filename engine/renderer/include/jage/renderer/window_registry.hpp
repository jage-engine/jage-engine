#pragma once
// Which bindless window holds the textures of a material, a decal material or a texture-draw pair (manual 15, "Texture windows").
#include <cstdint>
#include <map>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "jage/rhi/rhi.hpp"

namespace jage::renderer {

class WindowRegistry {
public:
    static constexpr std::uint32_t kAnyWindow = 0xFFFFFFFFu;
    enum class Holder : std::uint8_t { Material, Decal, TextureDraw };
    explicit WindowRegistry(rhi::Device& device) : device_(device) {}
    // A twin asks for a further index of its field's texture, one per tag (a sampler), so texture slots bind that texture twice.
    struct Twin { std::uint32_t* field = nullptr; std::uint32_t tag = 0; };
    // Rewrites each window texture field to its index in one window (manual 15, "Texture windows"); `held` takes the window
    // the call took a holder of, kAnyWindow when none (table devices, a refused set, a pair already held).
    [[nodiscard]] std::uint32_t place(std::span<std::uint32_t* const> fields, Holder holder, std::uint32_t window = kAnyWindow, std::uint32_t* held = nullptr, std::vector<std::uint32_t>* sources = nullptr, std::span<const Twin> twins = {});
    // The index a texture was bound at, of any index place gave it.
    [[nodiscard]] std::uint32_t source(std::uint32_t index) const;
    // One holder of the window leaves; the last one releases the window's aliases. Nothing for a window no set holds.
    void drop(std::uint32_t window);
    // The texture-draw pairs that read the texture at `index` leave their windows (the texture store's remove).
    void drop_texture(std::uint32_t index);
    // A global texture the renderer draws into (render, drawable runtime and storage textures): on texture slots a holder reads it
    // through its window like a window texture, since a slots draw reads an undeclared global index as white; drop_texture forgets it.
    void add_drawn_global(std::uint32_t index);
    [[nodiscard]] bool drawn_global(std::uint32_t index) const;
    // Windows keyed by texture set: the device's windows are 16 handles wide.
    [[nodiscard]] bool per_set() const noexcept { return device_.capabilities().window_first > 0; }
    [[nodiscard]] std::size_t held_windows() const;
    [[nodiscard]] std::uint32_t holders(std::uint32_t window) const;

private:
    struct Entry { std::vector<std::uint32_t> set, key, aliases; std::map<std::pair<std::uint32_t, std::uint32_t>, std::uint32_t> twins; std::uint32_t holders = 0; bool pair = false; };
    [[nodiscard]] std::uint32_t place_in_set(std::span<std::uint32_t* const> fields, Holder holder, std::uint32_t* held, std::span<const Twin> twins);
    [[nodiscard]] std::uint32_t place_packed(std::span<std::uint32_t* const> fields, std::uint32_t window);
    void drop_locked(std::uint32_t window);
    rhi::Device& device_;
    mutable std::mutex mutex_;
    std::map<std::vector<std::uint32_t>, std::uint32_t> by_set_;
    std::unordered_map<std::uint32_t, Entry> by_window_;
    std::unordered_map<std::uint32_t, std::uint32_t> primary_of_;  // an alias this registry made: its texture's primary index
    std::unordered_set<std::uint32_t> drawn_globals_;
};

}  // namespace jage::renderer
