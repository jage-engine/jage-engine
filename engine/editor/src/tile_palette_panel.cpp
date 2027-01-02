// Tile Palette window: tool icons, turn/mirror controls, Hierarchy-style layer list (eye, lock, active, dim others, double-click rename), tileset sheet with multi-tile stamps and drop-to-create.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/panels.hpp"
#include "jage/physics/tiles.hpp"
#include "jage/platform/time.hpp"
#include "jage/scene/document.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/drag.hpp"
#include "jage/ui/element.hpp"
#include "tile_palette.hpp"

namespace jage::editor {
namespace {
using core::json::Object;
using core::json::Value;
using ui::Element;
using ui::Rect;
namespace ph = jage::physics;
namespace sc = jage::scene;

std::string hex_id(std::uint64_t id) {
    if (id == 0) return {};
    char buf[17];
    std::snprintf(buf, sizeof buf, "%016llx", static_cast<unsigned long long>(id));
    return buf;
}

std::string stamp_readout(std::uint32_t w, std::uint32_t h, std::uint8_t turn) {
    const std::uint32_t sw = std::max(1u, w), sh = std::max(1u, h);
    const int deg = static_cast<int>(turn & 3u) * 90;
    const bool flip = (turn & 4u) != 0;
    if (sw == 1 && sh == 1 && deg == 0 && !flip) return {};
    std::string out = std::to_string(sw) + " x " + std::to_string(sh);
    if (flip) out += ", mirrored";
    if (deg != 0) out += ", turned " + std::to_string(deg) + "\xC2\xB0";
    return out;
}

void own_click(Element& e, std::function<void(Element&)> run) {
    e.on_click = run;
    e.on_pointer = [run = std::move(run)](Element& at, const ui::PointerEventRef& ev) {
        if (ev.kind == "up" && at.box().world.contains(ev.x, ev.y)) {
            const auto chosen = run;
            chosen(at);
        }
    };
}

class TilePalettePanel final : public Panel {
public:
    std::string_view id() const noexcept override { return "tile_palette"; }
    bool shows_values() const noexcept override { return false; }

    void tick(Session& s, Element& root, float) override {
        TilePalette& tp = tile_palette(s);
        const std::uint64_t doc_rev = s.active() ? s.active()->revision : 0;
        const std::string cur_scene = s.active() ? s.active()->name : std::string();
        if (tp.revision() != seen_rev_ || doc_rev != seen_doc_rev_ || cur_scene != seen_scene_ ||
            s.edit_marks.revision != seen_marks_rev_ || s.tool != seen_tool_ || ph::tileset_revision() != seen_ts_rev_) {
            dirty = true;
        } else if (tp.hover_revision() != seen_hover_rev_) {
            seen_hover_rev_ = tp.hover_revision();
            if (Element* st = root.find("tile-palette-status")) st->set_text(footer_text(tp));
        }
        if (std::exchange(focus_rename_, false) && root.document() != nullptr) {
            if (Element* field = root.find("tile-layer-rename")) {
                root.document()->focus(field);
                field->set_selection(rename_text_.size(), 0);
            }
        }
    }

    void build(Session& s, Element& root) override {
        TilePalette& tp = tile_palette(s);
        tp.sync_active_layer();
        seen_rev_ = tp.revision();
        seen_hover_rev_ = tp.hover_revision();
        seen_doc_rev_ = s.active() ? s.active()->revision : 0;
        seen_scene_ = s.active() ? s.active()->name : std::string();
        seen_marks_rev_ = s.edit_marks.revision;
        seen_tool_ = s.tool;
        seen_ts_rev_ = ph::tileset_revision();

        // 1. Tool icon strip: Select (S), Move (M), Brush (B), Rectangle (U), Line (L), Fill (G), Eraser (D), Picker (I).
        Element& tools_bar = add_child(root, "VisualElement", "tile-palette-tools", "jage-toolbar");
        struct ToolBtn { TileTool tool; Icon icon; const char* id; const char* tip; };
        constexpr ToolBtn kBtns[] = {
            {TileTool::Select, Icon::Select, "tile-tool-select", "Select (S)"},
            {TileTool::Move, Icon::Move, "tile-tool-move", "Move (M)"},
            {TileTool::Brush, Icon::Brush, "tile-tool-brush", "Brush (B)"},
            {TileTool::Rect, Icon::Rect, "tile-tool-rect", "Rectangle (U)"},
            {TileTool::Line, Icon::Line, "tile-tool-line", "Line (L)"},
            {TileTool::Fill, Icon::Fill, "tile-tool-fill", "Fill (G)"},
            {TileTool::Eraser, Icon::Eraser, "tile-tool-erase", "Eraser (D)"},
            {TileTool::Picker, Icon::Eyedropper, "tile-tool-pick", "Picker (I)"},
        };
        Element& seg = add_child(tools_bar, "VisualElement", "", "jage-segment");
        for (const ToolBtn& tb : kBtns) {
            const bool on = tp.tool == tb.tool && (tp.active() || s.camera.mode_2d);
            Element& b = add_icon_button(seg, tb.id, tb.icon, tb.tip, on ? "jage-seg jage-seg--on" : "jage-seg");
            b.on_click = [&s, t = tb.tool](Element&) { tile_palette(s).set_tool(t, true); };
        }
        segment_ends(seg);

        // 2. Turn / mirror icon controls and plain-language stamp/turn readout (empty when plain 1x1).
        Element& xform_bar = add_child(root, "VisualElement", "tile-palette-xform", "jage-toolbar");
        Element& xseg = add_child(xform_bar, "VisualElement", "", "jage-segment");
        Element& ccw = add_icon_button(xseg, "tile-turn-ccw", Icon::TurnLeft, "Turn left ([)", "jage-seg");
        ccw.on_click = [&s](Element&) { tile_palette(s).turn_stamp_ccw(); };
        Element& cw = add_icon_button(xseg, "tile-turn-cw", Icon::TurnRight, "Turn right (])", "jage-seg");
        cw.on_click = [&s](Element&) { tile_palette(s).turn_stamp_cw(); };
        Element& mx = add_icon_button(xseg, "tile-mirror-x", Icon::MirrorX, "Mirror across (Shift+[)", "jage-seg");
        mx.on_click = [&s](Element&) { tile_palette(s).mirror_stamp_x(); };
        Element& my = add_icon_button(xseg, "tile-mirror-y", Icon::MirrorY, "Mirror down (Shift+])", "jage-seg");
        my.on_click = [&s](Element&) { tile_palette(s).mirror_stamp_y(); };
        segment_ends(xseg);
        const std::uint8_t cur_turn = !tp.stamp_cells.empty() ? ph::tile_cell_turn(tp.stamp_cells.front()) : 0;
        add_child(xform_bar, "Label", "tile-turn-readout", "jage-dim jage-grow", stamp_readout(tp.stamp_w, tp.stamp_h, cur_turn));

        // 3. Layers list: left-aligned Hierarchy-style rows with active highlight, double-click rename, lock and eye.
        Element& lay_hdr = add_child(root, "VisualElement", "tile-layers-header", "jage-toolbar");
        add_child(lay_hdr, "Label", "", "jage-title jage-grow", "Layers");
        Element& dim_btn = add_child(lay_hdr, "Button", "tile-layers-dim", tp.dim_other_layers ? "jage-seg jage-seg--on" : "jage-seg", "Dim Others");
        dim_btn.set_attribute("tooltip", "Dim every TileLayer2D other than the active one in Edit Mode");
        dim_btn.on_click = [&s](Element&) {
            TilePalette& p = tile_palette(s);
            p.dim_other_layers = !p.dim_other_layers;
            p.touch();
        };
        Element& add_lay = add_child(lay_hdr, "Button", "tile-layer-add", "jage-seg", "+ Layer");
        add_lay.set_attribute("tooltip", "Create a new TileLayer2D using the active tileset (tile.layer.new)");
        add_lay.on_click = [&s](Element&) {
            TilePalette& p = tile_palette(s);
            Object args;
            if (p.tileset_id != 0) args.emplace_back("tileset", Value(hex_id(p.tileset_id)));
            else if (!p.tileset_path.empty()) args.emplace_back("tileset", Value(p.tileset_path));
            (void)s.run("tile.layer.new", Value(std::move(args)));
            p.touch();
        };

        const auto layers = tp.scene_tile_layers();
        const sc::Document* doc = s.active() ? s.active()->doc.get() : nullptr;
        Element& lay_list = add_child(root, "VisualElement", "tile-layers-list", "jage-rows");
        if (layers.empty()) {
            add_child(lay_list, "Label", "tile-layers-empty", "jage-hint", "No TileLayer2D in scene. Click + Layer to add one.");
        } else {
            for (std::size_t i = 0; i < layers.size(); ++i) {
                const sc::LocalId lid = layers[i];
                const sc::Entity* ent = doc ? doc->find(lid) : nullptr;
                const std::string lname = ent ? ent->name : lid.str();
                const bool is_active = lid == tp.active_layer;
                const bool hidden = doc != nullptr && mark_of(s.edit_marks.hidden, *doc, lid) != Mark::None;
                const bool locked = doc != nullptr && mark_of(s.edit_marks.locked, *doc, lid) != Mark::None;

                Element& row = add_child(lay_list, "VisualElement", "tile-layer-row-" + std::to_string(i),
                                         is_active ? "jage-row jage-row--selected" : "jage-row");
                row.set_picking(true);
                (void)add_icon(row, Icon::Grid, "jage-row__icon");
                if (renaming_layer_ == lid) {
                    Element& field = add_child(row, "TextField", "tile-layer-rename", "jage-grow jage-rename", rename_text_);
                    field.on_text_changed = [this](Element& e) { rename_text_ = e.text(); };
                    const auto finish = [this, &s](Element& e) {
                        const sc::LocalId target = std::exchange(renaming_layer_, {});
                        const std::string next = e.text();
                        if (!target.valid()) return;
                        const sc::Entity* cur = s.active() && s.active()->doc ? s.active()->doc->find(target) : nullptr;
                        if (cur != nullptr && !next.empty() && next != cur->name) {
                            (void)s.run("entity.rename", Value(Object{{"id", Value(target.str())}, {"name", Value(next)}}));
                        }
                        dirty = true;
                        tile_palette(s).touch();
                    };
                    field.on_confirm = finish;
                    field.on_blur = finish;
                    field.on_key_trickle = [this](Element&, ui::KeyboardEvent& k) {
                        if (k.key == ui::Key::Escape) { renaming_layer_ = {}; dirty = true; }
                    };
                } else {
                    const char* name_cls = hidden ? "jage-grow jage-row__name jage-row__name--disabled"
                                                  : (is_active ? "jage-grow jage-row__name jage-row--primary" : "jage-grow jage-row__name");
                    add_child(row, "Label", "", name_cls, lname);
                }

                Element& lock = add_icon_button(row, "tile-layer-lock-" + std::to_string(i), locked ? Icon::Lock : Icon::Unlock,
                                                locked ? "Unlock layer" : "Lock layer",
                                                locked ? "jage-ghost jage-eye jage-eye--off" : "jage-ghost jage-eye jage-eye--idle");
                own_click(lock, [&s, lid, locked](Element&) {
                    (void)s.run("view.lock", Value(Object{{"id", Value(lid.str())}, {"on", Value(!locked)}}));
                    tile_palette(s).touch();
                });
                Element& eye = add_icon_button(row, "tile-layer-eye-" + std::to_string(i), hidden ? Icon::EyeOff : Icon::Eye,
                                               hidden ? "Show layer" : "Hide layer",
                                               hidden ? "jage-ghost jage-eye jage-eye--off" : "jage-ghost jage-eye jage-eye--idle");
                own_click(eye, [&s, lid, hidden](Element&) {
                    (void)s.run("view.hide", Value(Object{{"id", Value(lid.str())}, {"on", Value(!hidden)}}));
                    tile_palette(s).touch();
                });

                row.on_click = [this, &s, lid, lname](Element&) {
                    const std::int64_t now = platform::monotonic_ns();
                    const bool twice = clicked_layer_ == lid && clicked_at_ > 0 && (now - clicked_at_) <= 450'000'000;
                    clicked_layer_ = lid;
                    clicked_at_ = twice ? 0 : now;
                    tile_palette(s).set_active_layer(lid);
                    if (twice) {
                        renaming_layer_ = lid;
                        rename_text_ = lname;
                        focus_rename_ = true;
                        dirty = true;
                    }
                };
            }
        }

        // 4. Tileset drop target & virtualized tile sheet grid (no 256-tile cap; holds shared_ptr to TileSetData).
        const auto ts = tp.current_tileset();
        if (!ts || ts->tiles.empty()) {
            Element& drop_box = add_child(root, "ScrollView", "tile-palette-drop", "jage-grow");
            wire_drop_target(s, drop_box);
            add_child(drop_box, "Label", "tile-palette-empty", "jage-hint", "Drop a sliced sprite sheet from Project here to create a .tileset.json.");
        } else {
            Element& ts_hdr = add_child(root, "VisualElement", "", "jage-toolbar");
            add_child(ts_hdr, "Label", "tile-palette-name", "jage-title jage-grow", ts->name + " (" + std::to_string(ts->tiles.size()) + ")");
            Element& save_st = add_child(ts_hdr, "Button", "tile-stamp-save", "jage-seg", "Save Stamp");
            save_st.set_attribute("tooltip", "Keep the current tile or multi-tile stamp in this tileset");
            save_st.on_click = [&s](Element&) {
                std::string err;
                (void)tile_palette(s).save_current_stamp("", err);
            };
            const std::uint64_t layer_ts = tp.active_layer_tileset_id();
            if (layer_ts != 0 && tp.tileset_id != 0 && layer_ts != tp.tileset_id) {
                add_child(root, "Label", "tile-palette-mismatch", "jage-hint", "Active layer uses a different tile set. Choose another layer or click + Layer.");
            }

            struct SheetModel {
                std::shared_ptr<const ph::TileSetData> ts;
                std::vector<std::size_t> order;
                std::uint32_t cols = 8;
            };
            auto sheet = std::make_shared<SheetModel>();
            sheet->ts = ts;
            sheet->cols = std::max(1u, ts->columns);
            sheet->order.resize(ts->tiles.size());
            for (std::size_t i = 0; i < ts->tiles.size(); ++i) sheet->order[i] = i;
            std::sort(sheet->order.begin(), sheet->order.end(), [&](std::size_t ia, std::size_t ib) {
                const ph::TileDef& a = ts->tiles[ia];
                const ph::TileDef& b = ts->tiles[ib];
                return a.order != b.order ? a.order < b.order : a.id < b.id;
            });

            Element& drop_box = add_child(root, "ScrollView", "tile-palette-drop", "jage-grow");
            wire_drop_target(s, drop_box);
            Element& grid = add_child(drop_box, "ListView", "tile-palette-sheet", "jage-rows");
            grid.set_focusable(false);
            wire_drop_target(s, grid);

            const std::uint16_t cur_primary = !tp.stamp_cells.empty() ? ph::tile_cell_id(tp.stamp_cells.front()) : 0;
            const std::uint32_t cur_sw = tp.stamp_w;
            const std::uint32_t cur_sh = tp.stamp_h;
            const std::size_t row_count = (sheet->order.size() + sheet->cols - 1) / sheet->cols;
            constexpr float kTileRowHeight = 40.0f;

            grid.on_bind_row = [this, &s, sheet, cur_primary, cur_sw, cur_sh](Element& row_el, std::size_t row_idx) {
                row_el.clear_children();
                row_el.set_text("");
                row_el.set_name("tile-sheet-row-" + std::to_string(row_idx));
                row_el.set_attribute("class", "jage-toolbar");
                const std::uint32_t cols = sheet->cols;
                const std::size_t row_start = row_idx * cols;
                const std::size_t row_end = std::min(sheet->order.size(), row_start + cols);
                for (std::size_t idx = row_start; idx < row_end; ++idx) {
                    const ph::TileDef& td = sheet->ts->tiles[sheet->order[idx]];
                    const bool chosen = td.id == cur_primary && cur_sw == 1 && cur_sh == 1;
                    Element& cell_btn = add_child(row_el, "Button", "tile-cell-" + std::to_string(td.id), chosen ? "jage-seg jage-seg--on" : "jage-seg", "");
                    cell_btn.set_attribute("tooltip", td.name + " (#" + std::to_string(td.id) + ")");
                    if (td.sprite != 0) {
                        Element& img = add_child(cell_btn, "Image", "", "jage-terrain-thumb");
                        img.set_attribute("src", "sprite:" + hex_id(td.sprite));
                    } else {
                        cell_btn.set_text(std::to_string(td.id));
                    }
                    const int col_i = static_cast<int>(idx % cols);
                    const int row_i = static_cast<int>(idx / cols);
                    cell_btn.on_click = [&s, tid = td.id](Element&) {
                        TilePalette& p = tile_palette(s);
                        p.select_single_tile(tid, 0);
                        p.set_tool(p.tool == TileTool::Eraser || p.tool == TileTool::Picker ? TileTool::Brush : p.tool, true);
                    };
                    cell_btn.on_pointer = [this, &s, col_i, row_i, sheet](Element&, const ui::PointerEventRef& ev) {
                        if (ev.kind == "down" && ev.button == 1) {
                            sheet_drag_ = true;
                            sheet_c0_ = sheet_c1_ = col_i;
                            sheet_r0_ = sheet_r1_ = row_i;
                        } else if (ev.kind == "move" && sheet_drag_) {
                            sheet_c1_ = col_i;
                            sheet_r1_ = row_i;
                        } else if (ev.kind == "up" && ev.button == 1 && sheet_drag_) {
                            sheet_drag_ = false;
                            if (sheet_c0_ != sheet_c1_ || sheet_r0_ != sheet_r1_) {
                                const int c0 = std::min(sheet_c0_, sheet_c1_), c1 = std::max(sheet_c0_, sheet_c1_);
                                const int r0 = std::min(sheet_r0_, sheet_r1_), r1 = std::max(sheet_r0_, sheet_r1_);
                                const std::uint32_t sw = static_cast<std::uint32_t>(c1 - c0 + 1);
                                const std::uint32_t sh = static_cast<std::uint32_t>(r1 - r0 + 1);
                                std::vector<std::uint16_t> cells(static_cast<std::size_t>(sw) * sh, 0);
                                for (int ry = r0; ry <= r1; ++ry) {
                                    for (int cx = c0; cx <= c1; ++cx) {
                                        const std::size_t k = static_cast<std::size_t>(ry) * sheet->cols + static_cast<std::size_t>(cx);
                                        if (k < sheet->order.size()) {
                                            const std::uint32_t sy = static_cast<std::uint32_t>(r1 - ry);
                                            const std::uint16_t tid = sheet->ts->tiles[sheet->order[k]].id;
                                            cells[static_cast<std::size_t>(sy) * sw + static_cast<std::uint32_t>(cx - c0)] = ph::pack_tile_cell(tid, 0);
                                        }
                                    }
                                }
                                TilePalette& p = tile_palette(s);
                                p.select_stamp(sw, sh, std::move(cells));
                                p.set_tool(TileTool::Brush, true);
                            }
                        }
                    };
                }
            };
            (void)grid.configure_list(row_count, kTileRowHeight);

            // 5. Saved own stamps strip.
            if (!ts->stamps.empty()) {
                Element& st_bar = add_child(root, "VisualElement", "tile-stamps-list", "jage-toolbar");
                add_child(st_bar, "Label", "", "jage-dim", "Stamps:");
                for (std::size_t i = 0; i < ts->stamps.size(); ++i) {
                    const ph::TileStamp& st = ts->stamps[i];
                    Element& sb = add_child(st_bar, "Button", "tile-stamp-" + std::to_string(i), "jage-seg", st.name);
                    sb.on_click = [&s, w = st.width, h = st.height, cells = st.cells](Element&) {
                        TilePalette& p = tile_palette(s);
                        p.select_stamp(w, h, cells);
                        p.set_tool(TileTool::Brush, true);
                    };
                }
            }
        }

        // 6. Status footer.
        Element& footer = add_child(root, "VisualElement", "tile-palette-footer", "jage-toolbar");
        add_child(footer, "Label", "tile-palette-status", "jage-dim jage-grow", footer_text(tp));
    }

private:
    static std::string footer_text(const TilePalette& tp) {
        if (!tp.status.empty()) return tp.status;
        std::string note = std::string(tile_tool_name(tp.tool));
        if (tp.has_hover) note += " (" + std::to_string(tp.hover_x) + ", " + std::to_string(tp.hover_y) + ")";
        return note;
    }
    static void wire_drop_target(Session& s, Element& el) {
        el.on_drag_over = [&s](Element&, ui::DragEvent& ev) {
            if (ev.data.type != "assets" || ev.data.items.empty() || s.assets() == nullptr) return;
            std::string rel = ev.data.items.front();
            if (rel.starts_with("assets/")) rel.erase(0, 7);
            const auto rec = s.assets()->find_path(rel);
            if (rec != nullptr && rec->kind == assets::Kind::Texture) {
                ev.accepted = true;
                ev.verb = "Create Tile Set from " + rel;
            }
        };
        el.on_drop = [&s](Element&, ui::DragEvent& ev) {
            if (ev.data.type != "assets" || ev.data.items.empty()) return;
            std::string err;
            (void)tile_palette(s).drop_sheet(ev.data.items.front(), err);
        };
    }

    std::uint64_t seen_rev_ = 0;
    std::uint64_t seen_hover_rev_ = 0;
    std::uint64_t seen_doc_rev_ = 0;
    std::string seen_scene_;
    std::uint64_t seen_marks_rev_ = 0;
    std::uint64_t seen_ts_rev_ = 0;
    std::string seen_tool_;
    bool sheet_drag_ = false;
    int sheet_c0_ = 0, sheet_r0_ = 0, sheet_c1_ = 0, sheet_r1_ = 0;
    sc::LocalId clicked_layer_{};
    std::int64_t clicked_at_ = 0;
    sc::LocalId renaming_layer_{};
    std::string rename_text_;
    bool focus_rename_ = false;
};

}  // namespace

std::unique_ptr<Panel> make_tile_palette_panel() { return std::make_unique<TilePalettePanel>(); }

}  // namespace jage::editor
