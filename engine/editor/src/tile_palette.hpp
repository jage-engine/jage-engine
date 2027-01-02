#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/editor/commands.hpp"
#include "jage/editor/session.hpp"
#include "jage/physics/tiles.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/document.hpp"
#include "jage/ui/element.hpp"

// Tile Palette state, interactive Scene view tools, async big fill, and tile.* commands.
namespace jage::editor {

inline constexpr std::string_view kTileTool = "tile";

enum class TileTool : std::uint8_t { Select = 0, Move = 1, Brush = 2, Rect = 3, Line = 4, Fill = 5, Eraser = 6, Picker = 7 };

[[nodiscard]] const char* tile_tool_name(TileTool tool) noexcept;

class TilePalette final : public CommandState {
public:
    explicit TilePalette(Session& s);
    ~TilePalette() override;

    TileTool tool = TileTool::Brush;
    scene::LocalId active_layer{};
    std::string tileset_path;
    std::uint64_t tileset_id = 0;
    std::uint32_t stamp_w = 1, stamp_h = 1;
    std::vector<std::uint16_t> stamp_cells;
    bool dim_other_layers = false;
    bool has_hover = false;
    int hover_x = 0, hover_y = 0;
    bool has_selection = false;
    int sel_x0 = 0, sel_y0 = 0, sel_x1 = 0, sel_y1 = 0;
    std::uint32_t clip_w = 0, clip_h = 0;
    std::vector<std::uint16_t> clip_cells;
    std::string status;

    [[nodiscard]] bool active() const noexcept { return s_.tool == kTileTool; }
    [[nodiscard]] bool dragging() const noexcept { return drag_active_; }
    [[nodiscard]] bool fill_pending() const noexcept;
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_; }
    [[nodiscard]] std::uint64_t hover_revision() const noexcept { return hover_revision_; }
    void touch() noexcept { ++revision_; }
    void touch_hover() noexcept { ++hover_revision_; }
    [[nodiscard]] std::uint64_t active_layer_tileset_id() const;
    void reset_project_state();
    void queue_tileset_reload(std::uint64_t id, std::string rel_path, bool removed);

    void set_tool(TileTool next, bool activate_scene_tool = true);
    void set_active_layer(scene::LocalId id);
    void set_tileset(const std::string& rel_path, std::uint64_t id);
    void sync_active_layer();
    [[nodiscard]] std::shared_ptr<const physics::TileSetData> current_tileset();
    [[nodiscard]] std::vector<scene::LocalId> scene_tile_layers() const;

    void select_single_tile(std::uint16_t id, std::uint8_t turn = 0);
    void select_stamp(std::uint32_t w, std::uint32_t h, std::vector<std::uint16_t> cells);
    void turn_stamp_ccw();
    void turn_stamp_cw();
    void mirror_stamp_x();
    void mirror_stamp_y();
    [[nodiscard]] bool save_current_stamp(std::string_view name, std::string& error);
    [[nodiscard]] bool drop_sheet(std::string_view asset_path, std::string& error);

    // Interactive Scene view pointer and key handlers (flat 2D view only).
    bool pointer(const ui::PointerEventRef& ev, float x, float y, float width, float height);
    bool key(platform::Key k, bool shift, bool accel);
    void tick();

    // Preview cells for scene_2d_overlay.cpp: (cell_x, cell_y, packed_cell) where id==0 means erase marker.
    struct PreviewCell { int x = 0, y = 0; std::uint16_t packed = 0; bool erase = false; };
    void collect_preview(std::vector<PreviewCell>& out) const;
    [[nodiscard]] bool layer_grid(float origin[2], float& cell_size, float& depth) const;

private:
    struct PendingFill;
    struct PendingReload;

    bool screen_to_cell(float x, float y, float width, float height, int& cx, int& cy) const;
    void begin_async_fill(scene::LocalId layer_id, int sx, int sy);
    void commit_brush_or_erase();
    void commit_rect();
    void commit_line();
    void commit_move();
    void copy_selection(bool cut);
    void paste_clipboard();
    void delete_selection();
    void pump_tileset_reloads();
    [[nodiscard]] bool check_palette_matches_active_layer(std::string& error) const;

    Session& s_;
    std::uint64_t revision_ = 1;
    std::uint64_t hover_revision_ = 1;
    std::string seen_scene_name_;
    scene::LocalId seen_layer_{};
    std::uint64_t seen_layer_ts_ = 0;
    bool drag_active_ = false;
    int drag_x0_ = 0, drag_y0_ = 0, drag_x1_ = 0, drag_y1_ = 0;
    std::vector<std::pair<int, int>> stroke_cells_;
    std::vector<PreviewCell> move_preview_cells_;
    std::unique_ptr<PendingFill> pending_fill_;
    std::unique_ptr<PendingReload> pending_reload_;
};

[[nodiscard]] TilePalette& tile_palette(Session& s);
[[nodiscard]] const TilePalette* find_tile_palette(const Session& s) noexcept;
void link_tile_palette_commands() noexcept;

}  // namespace jage::editor
