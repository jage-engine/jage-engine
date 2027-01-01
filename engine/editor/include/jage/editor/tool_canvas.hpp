#pragma once
// Maps a tool draws while the scene runs (manual 14, "Tool canvas"): they stand in the place of the project's maps until the canvas ends.
#include <array>
#include <compare>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "jage/jobs/load_room.hpp"
#include "jage/renderer/tool_textures.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::editor {

// One size, one or more maps, drawn in tiles. Every call comes on one thread, the session's, and none of them waits for the card.
class ToolCanvas {
public:
    static constexpr std::uint32_t kTile = 256;  // texels a side
    struct Tile {
        std::uint32_t x = 0, y = 0;  // in tiles, from the first texel on
        friend constexpr auto operator<=>(const Tile&, const Tile&) = default;
    };
    struct Map {
        renderer::ToolTexturePlace place;  // without one it is drawn and read back, and no material shows it
        rhi::Format format = rhi::Format::RGBA8Srgb;  // takes() names the others
        std::array<float, 4> clear{};      // every level holds it until the first draw
    };
    struct Desc {
        std::uint32_t width = 0, height = 0;
        std::vector<Map> maps;
        jobs::LoadRoom::Free free;  // what the canvas may take; without one the smaller word of the system and the card
    };
    // One, two or four channels of 8 bits, one or four of 16 bits.
    [[nodiscard]] static bool takes(rhi::Format format) noexcept;
    // Null with the reason: a size or a format the card lacks, or less free memory than the maps need.
    [[nodiscard]] static std::unique_ptr<ToolCanvas> create(rhi::Device& device, Desc desc, std::string& error);
    ~ToolCanvas();  // the project's maps are back with the next frame
    ToolCanvas(const ToolCanvas&) = delete;
    ToolCanvas& operator=(const ToolCanvas&) = delete;

    [[nodiscard]] std::uint32_t width() const noexcept { return desc_.width; }
    [[nodiscard]] std::uint32_t height() const noexcept { return desc_.height; }
    [[nodiscard]] std::size_t maps() const noexcept { return maps_.size(); }
    [[nodiscard]] rhi::TextureHandle texture(std::size_t map) const noexcept { return maps_[map].texture; }
    [[nodiscard]] rhi::Rect texels(Tile tile) const noexcept;  // smaller for the last tiles of an uneven size
    [[nodiscard]] std::vector<Tile> tiles(const rhi::Rect& texels) const;  // those the rectangle touches
    [[nodiscard]] std::vector<Tile> all_tiles() const;

    // False while the program of the mips is still made beside the frames. A draw before that waits for it.
    [[nodiscard]] bool ready() const noexcept { return build_.done() || !build_.started(); }
    // The tool's own pass over the touched tiles, called once within draw: level 0 of every map is a render target before and after it.
    // What it draws outside of these tiles has no mips.
    using Pass = std::function<void(rhi::CommandList& list, std::span<const Tile> tiles)>;
    // Records the pass, makes the mips of these tiles and submits: frames submitted after it show the maps in their places. Between two frames,
    // or within one before its own submit. False with the reason: nothing was drawn.
    [[nodiscard]] bool draw(std::span<const Tile> tiles, const Pass& pass, std::string& error);

    // Level 0 of one tile of one map, rows without padding.
    struct Texels {
        std::size_t map = 0;
        Tile tile;
        std::uint32_t width = 0, height = 0;
        std::vector<std::uint8_t> bytes;
    };
    enum class Reading : std::uint8_t { Waits, Done, Failed };
    // Asks for these tiles of every map as the last draw left them; the number take() answers to, 0 with the reason.
    [[nodiscard]] std::uint64_t read(std::span<const Tile> tiles, std::string& error);
    // Done gives the texels once. Failed: the card lost them, or nobody asked for this number.
    [[nodiscard]] Reading take(std::uint64_t reading, std::vector<Texels>& out);

    [[nodiscard]] std::uint64_t bytes() const noexcept { return bytes_; }  // on the card, readings beside it
    [[nodiscard]] static std::uint64_t held_bytes() noexcept;              // of every canvas of the process
    [[nodiscard]] static std::uint64_t needed_bytes(const Desc& desc);

private:
    struct Level { std::uint32_t offset = 0, pitch = 0, width = 0, height = 0; };  // in the work buffer
    // Levels made one from the other in the work buffer: `levels[0]` is copied in, the others are copied back.
    struct Job {
        std::size_t map = 0;
        std::uint32_t first = 0, x = 0, y = 0;  // the texture's level of levels[0] and its first texel there
        std::vector<Level> levels;
        std::uint32_t bytes = 0;
    };
    struct Shown { rhi::TextureHandle texture; std::uint32_t texel_bytes = 0, code = 0; };
    struct Recording { rhi::CommandList* list = nullptr; std::uint64_t value = 0; };
    struct Asked {
        std::uint64_t number = 0, value = 0;
        rhi::BufferHandle buffer;
        rhi::ReadbackTicket ticket;
        std::vector<Texels> texels;
        std::vector<Level> places;
    };
    struct Program;

    ToolCanvas(rhi::Device& device, Desc desc);
    [[nodiscard]] bool make(std::string& error);
    void make_program();
    [[nodiscard]] bool clear(std::string& error);
    [[nodiscard]] bool sorted_tiles(std::span<const Tile> tiles, std::vector<Tile>& out, std::string& error) const;
    [[nodiscard]] static Job tile_row(const Desc& desc, std::size_t map, Tile first, std::uint32_t count);
    [[nodiscard]] static Job upper_levels(const Desc& desc, std::size_t map);
    [[nodiscard]] static std::uint64_t work_bytes(const Desc& desc);
    void record_mips(rhi::CommandList& list, std::span<const Tile> tiles);
    void record_jobs(rhi::CommandList& list, std::span<Job> jobs);
    [[nodiscard]] Recording& next_list();
    [[nodiscard]] bool submit(Recording& recording, std::string& error);

    rhi::Device& device_;
    Desc desc_;
    std::uint32_t mips_ = 1;
    std::vector<Shown> maps_;
    rhi::BufferHandle work_;
    std::uint64_t bytes_ = 0, work_size_ = 0, readings_ = 0;
    std::vector<Recording> lists_;
    std::vector<Asked> asked_;
    std::unique_ptr<Program> program_;
    renderer::ToolTextures places_;
    bool shown_ = false;
    rhi::OffFrameBuild build_;
};

}  // namespace jage::editor
