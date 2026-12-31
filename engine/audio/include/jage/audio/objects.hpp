#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "jage/audio/spatial.hpp"
#include "jage/core/registry.hpp"

// Sounds handed to a renderer with a place of their own instead of being mixed into the channels (manual chapter 30, "Object audio").
namespace jage::audio {

constexpr std::uint32_t kMaxObjects = 32;
constexpr std::uint32_t kMaxObjectFrames = 512;

// One block of the mixer: the objects that sound in it, each mono, with its place in the listener's frame in metres at the block's two ends.
struct ObjectBlock {
    std::uint32_t frames = 0, count = 0;
    std::array<const float*, kMaxObjects> samples{};
    std::array<std::uint8_t, kMaxObjects> id{};  // below ObjectInfo::objects, the same for as long as a sound keeps its object
    std::array<Vec3, kMaxObjects> from{}, to{};
};

struct ObjectInfo {
    std::string name;           // "apple", "windows", "null"
    std::string output;         // what it renders for: "headphones", "built-in speakers", "external speakers", "the endpoint"
    std::uint32_t objects = 0;  // at once, up to kMaxObjects
    bool external = false;      // the objects reach the listener beside the mixer's channels: a capture of those gets them panned
};

class ObjectRenderer {
public:
    virtual ~ObjectRenderer() = default;
    [[nodiscard]] virtual ObjectInfo info() const = 0;
    // How many of ObjectInfo::objects it can play now, asked every frame: the voices past them are mixed.
    [[nodiscard]] virtual std::uint32_t places() const noexcept { return kMaxObjects; }
    // On the audio thread, once per block and with none as well (a tail rings out): adds the objects to `out` unless they are external.
    virtual void render(const ObjectBlock& block, float* out, std::uint32_t channels) noexcept = 0;
};

struct ObjectRendererDesc {
    std::uint32_t rate = 48000, channels = 2;
    bool headphones = false;  // the project says so (audio.binaural); else the renderer looks at the endpoint
};
using ObjectRendererFactory = std::unique_ptr<ObjectRenderer> (*)(const ObjectRendererDesc& desc, std::string& error);
struct ObjectRendererEntry { std::string_view name; ObjectRendererFactory factory; bool native; };
extern core::Registry<ObjectRendererEntry> object_renderer_registry;
// A platform adds its renderer with one line at namespace scope; `native`: the one an empty name opens.
#define JAGE_OBJECT_RENDERER(name, factory, native) JAGE_REGISTER(::jage::audio::object_renderer_registry, ::jage::audio::ObjectRendererEntry{name, factory, native})
[[nodiscard]] std::unique_ptr<ObjectRenderer> open_object_renderer(std::string_view name, const ObjectRendererDesc& desc, std::string& error);

}  // namespace jage::audio
