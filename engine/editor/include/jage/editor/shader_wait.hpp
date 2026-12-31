#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace jage::renderer { class Renderer; }

namespace jage::editor {

struct ViewLoads {
    std::size_t pending = 0, prefabs = 0;
    bool stencil = false, index = false, volumes = false, effects = false, texts = false;
    std::size_t impostors = 0;
    [[nodiscard]] std::size_t total() const noexcept { return pending + prefabs + stencil + index + volumes + effects + texts + impostors; }
};

class ViewLoadWatch {
public:
    [[nodiscard]] std::string slow(const ViewLoads& loads, std::int64_t now);
    static void warn(std::string_view view, std::string_view slow, const renderer::Renderer* renderer, std::string names, std::string_view scene);

private:
    std::array<std::int64_t, 8> deadlines_{};
};

// What a view's picture lacks of what is still read or made beside its frames, by name (manual 14, "Taking a picture").
struct ViewLacks {
    std::string names;   // empty: nothing
    bool comes = false;  // some of it is on its way: a later frame has it
    bool first = false;  // the view has drawn no picture yet
    bool starts = false; // what draws it is still being made beside the frames
    void add(std::string_view what, bool on_its_way = true) {
        if (!names.empty()) names += "; ";
        names += what;
        comes = comes || on_its_way;
    }
};

// What a view's frames in a window leave out while its shaders and pipelines are made beside them (manual 14, "First frame").
class ShaderWait {
public:
    static constexpr std::int64_t kPictureNs = 30'000'000'000;  // what a saved picture waits at most

    // After a frame drew with `r`: true while another has to follow, since a draw may be out of this one or the view still `holds` its last mode.
    bool frame(const renderer::Renderer& r, bool holds = false);
    [[nodiscard]] bool waiting() const noexcept { return waiting_; }

private:
    std::uint64_t asked_ = 0;
    bool missing_ = false, waiting_ = false;
};

}  // namespace jage::editor
