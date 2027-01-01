#pragma once
// A tool's textures in the place of a project's maps (manual 15, "Tool textures"): every renderer of the device reads them from its next frame on.
#include <array>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/rhi/rhi.hpp"

namespace jage::assets { class Manifest; }

namespace jage::renderer {

// The map of a project file, for every material that reads it, or one slot of one material, whether the material has a map there or not.
struct ToolTexturePlace {
    // A number or colour of the material while the texture is shown; the material's own is back with the map.
    struct Value {
        std::string name;  // "_Smoothness"
        std::array<float, 4> is{};
        friend bool operator==(const Value&, const Value&) = default;
    };
    std::vector<std::string> names;  // of the file, as the texture store's keys begin
    std::uint64_t material = 0;
    std::string slot;                // the material's own name for it, "_BumpMap"
    std::vector<Value> values;       // with a slot alone
    [[nodiscard]] static ToolTexturePlace map(const assets::Manifest& manifest, std::string_view path);
    [[nodiscard]] static ToolTexturePlace slot_of(std::uint64_t material, std::string_view slot, std::vector<Value> values = {});
    [[nodiscard]] bool same_place(const ToolTexturePlace& other) const { return names == other.names && material == other.material && slot == other.slot; }
    [[nodiscard]] bool valid() const noexcept { return material != 0 ? !slot.empty() : !names.empty(); }
    friend bool operator==(const ToolTexturePlace&, const ToolTexturePlace&) = default;
};

// The places one tool holds. Its end, by whatever way, gives the project's maps back, as the project's files stand then.
class ToolTextures {
public:
    explicit ToolTextures(rhi::Device& device) : device_(&device) {}
    ~ToolTextures() { let_go(); }
    ToolTextures(const ToolTextures&) = delete;
    ToolTextures& operator=(const ToolTextures&) = delete;

    // Without a texture the place is let go. The caller owns the texture: one that left its place may be destroyed at once.
    struct Shown { ToolTexturePlace place; rhi::TextureHandle texture; };

    // On any thread, after the submit that left the textures shader readable: 2D, Bindless, with the mips they have. A frame reads all of them or none.
    [[nodiscard]] bool show(std::span<const Shown> shown, std::string& error);
    void drawn();  // after the submit that changed what a shown texture holds: views that rest draw again
    void let_go();

private:
    rhi::Device* device_;
};

// The renderer's side: what is shown on a device, the later over the earlier, and a number that changes with it.
struct ToolTexturesNow {
    std::uint64_t version = 0, places = 0;  // `places`: changes with what is shown where, not with what a texture holds
    std::vector<ToolTextures::Shown> shown;
    struct Slot {
        std::string key;  // of the store, where the tool's texture is read
        std::vector<ToolTexturePlace::Value> values;
        friend bool operator==(const Slot&, const Slot&) = default;
    };
    std::map<std::uint64_t, std::map<std::string, Slot>> slots;  // of every device: by material and slot
};
[[nodiscard]] std::uint64_t tool_textures_version() noexcept;  // on any thread; 0 while no tool ever showed one
[[nodiscard]] ToolTexturesNow tool_textures_now(const rhi::Device& device);
[[nodiscard]] std::string tool_slot_key(const ToolTexturePlace& place);
[[nodiscard]] ToolTexturePlace tool_slot_place(const std::string& key);  // the place such a key was made of
[[nodiscard]] std::uint64_t tool_texture_bytes(const rhi::TextureDesc& desc) noexcept;  // of every level

}  // namespace jage::renderer
