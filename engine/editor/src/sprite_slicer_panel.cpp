// The Project selection's sprite sheet and its proposed import table (manual 46).
#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <utility>

#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/core/profiler.hpp"
#include "jage/editor/panels.hpp"
#include "jage/ui/canvas.hpp"

namespace jage::editor {
namespace {
using core::json::Array;
using core::json::Object;
using core::json::Value;
using ui::Element;
using ui::Rect;

struct SliceOptions {
    bool alpha = false, diagonals = true, skip_empty = true;
    std::string threshold = "1";
    std::array<std::string, 2> cell{"16", "16"}, offset{"0", "0"}, spacing{"0", "0"}, pivot{"0.5", "0.5"};

    bool parameters(Value& args, std::string& error) const {
        const auto pair = [&](const char* name, const auto& fields) {
            Array values;
            for (const std::string& text : fields) {
                Value number;
                core::json::ParseError pe;
                if (!core::json::parse(text, number, pe) || !number.is_number()) {
                    error = std::string("Enter two numbers for ") + name + ".";
                    return false;
                }
                values.push_back(std::move(number));
            }
            args.set(name, Value(std::move(values)));
            return true;
        };
        if (!pair("pivot", pivot)) return false;
        args.set("mode", Value(alpha ? "alpha" : "grid"));
        if (alpha) {
            Value opacity;
            core::json::ParseError pe;
            if (!core::json::parse(threshold, opacity, pe) || !opacity.is_number()) {
                error = "Enter an alpha threshold from 1 to 255.";
                return false;
            }
            args.set("threshold", std::move(opacity));
            args.set("diagonals", Value(diagonals));
        } else {
            if (!pair("cell", cell) || !pair("offset", offset) || !pair("spacing", spacing)) return false;
            args.set("skip_empty", Value(skip_empty));
        }
        return true;
    }
};

class SpriteSlicer final : public Panel {
public:
    std::string_view id() const noexcept override { return "slicer"; }
    bool shows_values() const noexcept override { return false; }
    void tick(Session& s, Element&, float) override {
        if (s.asset_selection != path_) dirty = true;
    }
    void build(Session& s, Element& root) override {
        path_ = s.asset_selection;
        auto* db = s.assets();
        const auto record = db ? db->find_path(s.asset_selection) : nullptr;
        if (!record || record->kind != assets::Kind::Texture || !record->imported || db->package_asset(record->path)) {
            sheet_.reset();
            discard();
            add_child(root, "Label", "slice-empty", "jage-hint", "Select an imported texture in Project. Package textures are read-only.");
            return;
        }
        if (record != sheet_) load(record);
        if (!width_ || !height_) {
            add_child(root, "Label", "", "jage-hint", "Reimport the texture to read its size.");
            return;
        }
        auto& bar = add_child(root, "VisualElement", "", "jage-toolbar");
        add_child(bar, "Label", "slice-path", "jage-title jage-grow", record->path);
        add_child(bar, "Label", "", "jage-dim", std::to_string(width_) + " x " + std::to_string(height_) + " px");
        auto& body = add_child(root, "VisualElement", "", "jage-browser jage-grow");
        auto& canvas = add_child(body, "VisualElement", "slice-canvas", "jage-slice-canvas");
        auto& image = add_child(canvas, "Image", "slice-image", "jage-slice-image");
        image.set_attribute("src", "sheet:" + record->path);
        image.on_paint = [this](Element&, ui::DrawList& out, const Rect& r) { paint(out, r); };
        image.on_pointer = [this](Element& el, const ui::PointerEventRef& ev) {
            if (ev.kind == "down" && ev.button == 0) pick(el.box().world, ev.x, ev.y);
        };
        auto& controls = add_child(body, "ScrollView", "slice-options", "jage-slice-options");
        build_controls(root, controls);
        auto& buttons = add_child(controls, "VisualElement", "", "jage-toolbar");
        auto& preview = add_child(buttons, "Button", "slice-preview", "jage-grow", "Preview");
        preview.on_click = [this, &s](Element&) { run(s, true); };
        auto& apply = add_child(buttons, "Button", "slice-apply", "jage-grow", "Apply");
        apply.set_enabled(ready_);
        apply.on_click = [this, &s](Element&) { if (ready_) run(s, false); };
        add_child(controls, "Label", "slice-status", failed_ ? "jage-console--warning" : "jage-dim", status_);
        auto& footer = add_child(root, "VisualElement", "", "jage-toolbar");
        add_child(footer, "Label", "slice-info", "jage-grow", selection());
        for (const bool next : {false, true}) {
            auto& step = add_child(footer, "Button", next ? "slice-next" : "slice-prev", "", next ? "Next" : "Prev");
            step.set_enabled(table_.sprites.size() > 1);
            step.on_click = [this, next](Element&) {
                const auto n = table_.sprites.size();
                if (n) { selected_ = (selected_ + (next ? 1 : n - 1)) % n; dirty = true; }
            };
        }
    }

private:
    void discard() {
        ready_ = failed_ = false;
        table_ = {};
        selected_ = 0;
        status_ = "Preview to check the cuts.";
    }
    void load(const std::shared_ptr<const assets::AssetRecord>& record) {
        discard();
        sheet_ = record;
        const auto dimension = [&](const char* name) {
            const Value* v = record->metadata.find(name);
            return v && v->is_number() && v->as_int() > 0 && v->as_int() <= assets::kMaxImageSide ? static_cast<std::uint32_t>(v->as_int()) : 0u;
        };
        width_ = dimension("width");
        height_ = dimension("height");
        options_ = SliceOptions{};
        options_.cell = {std::to_string(std::min(16u, width_)), std::to_string(std::min(16u, height_))};
        std::string error;
        if (!assets::read_sprite_table(record->metadata, table_, error) || table_.sprites.empty()) {
            table_ = {};
            return;
        }
        status_ = "Saved sprite table";
        const auto& first = table_.sprites.front().rect;
        const bool regular = std::all_of(table_.sprites.begin(), table_.sprites.end(), [&](const auto& d) {
            const auto& r = d.rect;
            return r.width == first.width && r.height == first.height && r.x % r.width == 0 && (height_ - r.y - r.height) % r.height == 0;
        });
        if (regular) options_.cell = {std::to_string(first.width), std::to_string(first.height)};
        else options_.alpha = true;
    }
    void run(Session& s, bool preview) {
        const auto hold = s.asset_lock();
        auto* db = s.assets();
        dirty = true;
        discard();
        failed_ = true;
        if (!db || !sheet_ || s.asset_selection != sheet_->path || db->find_path(s.asset_selection) != sheet_ ||
            db->package_asset(sheet_->path) || db->source_current(*sheet_) != assets::SourceMatch::Same) {
            status_ = "Texture changed. Rescan and preview again.";
            return;
        }
        const auto manifest = db->manifest_snapshot();
        const auto* entry = manifest ? manifest->find(sheet_->id) : nullptr;
        if (!entry || (!preview && core::json::write(entry->settings) != preview_settings_)) {
            status_ = "Import settings changed. Preview again.";
            return;
        }
        Value args(Object{{"path", Value(sheet_->path)}, {"preview", Value(preview)}});
        if (!options_.parameters(args, status_)) return;
        auto result = s.run("sprite.slice", args);
        if (!result.ok) { status_ = result.error; return; }
        if (!preview) {
            const auto imported = db->find_path(s.asset_selection);
            if (!imported || !imported->imported) { status_ = "Reimport failed. Check Project."; return; }
            const auto kept = options_;
            load(imported);
            options_ = kept;
            status_ = "Applied " + std::to_string(table_.sprites.size()) + " sprites.";
            return;
        }
        auto* regions = result.value.find("regions");
        if (!regions || regions->as_array().empty()) { status_ = "No sprites found. Check the settings."; return; }
        Value settings(Object{{"sprite_mode", Value("multiple")}});
        settings.set("sprites", std::move(*regions));
        if (!assets::parse_sprite_import(settings, width_, height_, table_, status_)) { table_ = {}; return; }
        preview_settings_ = core::json::write(entry->settings);
        ready_ = true;
        failed_ = false;
        status_ = "Preview only. Apply replaces the entire sprite table.";
    }
    void build_controls(Element& root, Element& controls) {
        auto& mode = add_child(controls, "Dropdown", "slice-mode", "");
        mode.set_attribute("choices", "Grid,Alpha");
        mode.set_selected_index(options_.alpha ? 1u : 0u);
        mode.on_change = [this](Element& el) {
            options_.alpha = el.selected_index() == 1;
            discard();
            dirty = true;
        };
        const auto field = [this, &root](Element& parent, const std::string& id, std::string& value) {
            auto& input = add_child(parent, "TextField", id, "jage-slice-input");
            input.set_text(value);
            input.on_text_changed = [this, &root, &value](Element& el) {
                value = el.text();
                discard();
                root.find("slice-apply")->set_enabled(false);
                root.find("slice-prev")->set_enabled(false);
                root.find("slice-next")->set_enabled(false);
                root.find("slice-info")->set_text(selection());
                auto* status = root.find("slice-status");
                status->set_attribute("class", "jage-dim");
                status->set_text(status_);
            };
        };
        const auto pair = [&](const char* title, const std::string& name, auto& values) {
            auto& row = add_child(controls, "VisualElement", "", "jage-row");
            add_child(row, "Label", "", "jage-field__label", title);
            field(row, name + "-x", values[0]);
            field(row, name + "-y", values[1]);
        };
        const auto toggle = [&](const char* name, const char* title, bool& value) {
            auto& input = add_child(controls, "Toggle", name, "", title);
            input.set_checked(value);
            input.on_change = [this, &value](Element& el) { value = el.checked(); discard(); dirty = true; };
        };
        if (options_.alpha) {
            auto& row = add_child(controls, "VisualElement", "", "jage-row");
            add_child(row, "Label", "", "jage-field__label", "Threshold");
            field(row, "slice-threshold", options_.threshold);
            toggle("slice-diagonals", "Join corners", options_.diagonals);
        } else {
            pair("Cell size", "slice-cell", options_.cell);
            pair("Offset", "slice-offset", options_.offset);
            pair("Spacing", "slice-spacing", options_.spacing);
            toggle("slice-skip", "Skip empty cells", options_.skip_empty);
        }
        pair("Pivot", "slice-pivot", options_.pivot);
    }

    std::string selection() const {
        if (table_.sprites.empty()) return "Select a region after previewing.";
        const auto& d = table_.sprites[selected_];
        const auto& r = d.rect;
        return std::to_string(selected_ + 1) + " / " + std::to_string(table_.sprites.size()) + "    " + d.name + "    " +
               std::to_string(r.width) + " x " + std::to_string(r.height) + " px    (" + std::to_string(r.x) + ", " + std::to_string(r.y) + ")";
    }

    // Match the integer thumbnail dimensions and the painter's scale-to-fit placement.
    Rect fit(const Rect& box) const {
        const auto longest = std::max(width_, height_);
        const auto side = std::min(longest, 1024u);
        const auto w = static_cast<float>(std::max(1u, width_ * side / longest));
        const auto h = static_cast<float>(std::max(1u, height_ * side / longest));
        const auto scale = std::min(box.width / w, box.height / h);
        return {box.x + (box.width - w * scale) / 2, box.y + (box.height - h * scale) / 2, w * scale, h * scale};
    }
    Rect bounds(const Rect& sheet, const assets::SpriteRect& r) const {
        const float sx = sheet.width / static_cast<float>(width_), sy = sheet.height / static_cast<float>(height_);
        return {sheet.x + sx * static_cast<float>(r.x), sheet.y + sy * static_cast<float>(height_ - r.y - r.height),
                sx * static_cast<float>(r.width), sy * static_cast<float>(r.height)};
    }
    void pick(const Rect& box, float x, float y) {
        const auto image = fit(box);
        const auto n = table_.sprites.size();
        for (std::size_t i = 1; i <= n; ++i) {
            const auto index = (selected_ + i) % n;
            const auto r = bounds(image, table_.sprites[index].rect);
            if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height) {
                selected_ = index;
                dirty = true;
                return;
            }
        }
    }
    void paint(ui::DrawList& out, const Rect& box) const {
        if (table_.sprites.empty() || box.width <= 0 || box.height <= 0) return;
        JAGE_PROFILE_ZONE("sprite.slicer.paint", "editor");
        const auto image = fit(box);
        const float thin[4] = {1, 1, 1, 1}, thick[4] = {2, 2, 2, 2};
        const ui::Color accent{1, 0.75f, 0.18f, 1};
        out.push_clip(box);
        for (const auto& d : table_.sprites) {
            const auto r = bounds(image, d.rect);
            if (r.width < 2 || r.height < 2) out.rect(r, ui::Color{0.25f, 0.85f, 1, 0.45f});
            else out.border(r, ui::Color{0.25f, 0.85f, 1, 0.9f}, thin);
        }
        const auto& d = table_.sprites[selected_];
        const auto r = bounds(image, d.rect);
        out.border(r, accent, thick);
        const float x = r.x + r.width * d.pivot.x, y = r.y + r.height * (1 - d.pivot.y);
        out.rect({x - 5, y - 1, 10, 2}, accent);
        out.rect({x - 1, y - 5, 2, 10}, accent);
        out.pop_clip();
    }

    std::shared_ptr<const assets::AssetRecord> sheet_;
    SliceOptions options_;
    assets::SpriteImport table_;
    std::size_t selected_ = 0;
    std::uint32_t width_ = 0, height_ = 0;
    bool ready_ = false, failed_ = false;
    std::string path_, status_, preview_settings_;
};
}  // namespace

std::unique_ptr<Panel> make_sprite_slicer_panel() { return std::make_unique<SpriteSlicer>(); }
}  // namespace jage::editor
