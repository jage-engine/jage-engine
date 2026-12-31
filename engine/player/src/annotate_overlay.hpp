#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/window.hpp"
#include "jage/player/annotate.hpp"
#include "jage/player/annotate_draft.hpp"
#include "jage/player/annotate_marks.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"

namespace jage::player::annotate {

enum class OverlayAction : std::uint8_t {
    None = 0,
    Save = 1,
    Share = 2,
    Cancel = 3,
};

struct OverlaySaveRequest {
    bool share = false;
    bool include_clip = false;
};

struct OverlayCallbacks {
    std::function<void(float px, float py, std::optional<Pick3D>& p3d, std::optional<PickUI>& pui)> pick_at;
};

struct HotkeySpec {
    bool disabled = false;
    platform::Key key = platform::Key::F9;
    platform::Modifiers mods{};
};

[[nodiscard]] bool parse_hotkey(std::string_view text, HotkeySpec& out, std::string& error);
[[nodiscard]] bool hotkey_matches(const HotkeySpec& spec, const platform::Event& e) noexcept;

class Overlay {
public:
    static constexpr std::uint64_t kFrameImageKey = 0x4A414745414E4E01ULL;

    Overlay();
    ~Overlay();

    [[nodiscard]] bool open() const noexcept { return open_; }
    // A draft with marks stays when the overlay closes; the next opening shows it again with its own picture.
    [[nodiscard]] bool has_draft() const noexcept { return !desk_.draft.empty(); }
    void open_overlay(Draft fresh, bool recording_active, OverlayCallbacks callbacks);
    void reopen(bool recording_active, OverlayCallbacks callbacks);
    void close_overlay();
    void drop_draft();        // it was saved
    void keep(DraftDesk desk) { desk_ = std::move(desk); }  // another host's, for the next opening
    [[nodiscard]] DraftDesk take_desk();                    // for another host
    bool discard();                                         // false without a draft
    [[nodiscard]] bool waits_for_draft() const noexcept { return open_ && desk_.draft.empty() && !desk_.draft.marks.dragging(); }
    void restore(Draft draft);  // one an ended program left, into the open overlay
    void copy_to(DraftCopy& copy) const { copy.follow(desk_); }
    [[nodiscard]] const Draft& draft() const noexcept JAGE_LIFETIMEBOUND { return desk_.draft; }

    // A failed save stands in the bar; a saved one is told over the running game for some seconds.
    void show_failure(std::string_view error);
    void show_saved(std::string text, bool shared);
    [[nodiscard]] bool telling() const noexcept;

    void handle_event(const platform::Event& e);
    [[nodiscard]] OverlayAction take_action(OverlaySaveRequest& out);

    // Draws the frozen frame, the marks and the bar, or over a running game only what show_saved tells.
    bool prepare(rhi::Device& device, rhi::Format target_format, std::uint32_t width, std::uint32_t height, float dpi_scale = 1.0f);
    void record_uploads(rhi::CommandList& cl);
    void draw(rhi::CommandList& cl, std::uint32_t width, std::uint32_t height);
    void release_device();

    [[nodiscard]] platform::CursorShape cursor_shape() const noexcept;  // the tool over the picture, the document's over the bar

    // Programmatic helpers for tests and direct save actions.
    void set_category(std::string_view category);
    void set_summary(std::string_view summary);
    void set_include_clip(bool include) noexcept { include_clip_ = include && recording_active_; }
    void trigger_save(bool share);
    void trigger_cancel();
    [[nodiscard]] const std::vector<Pin>& pins() const noexcept JAGE_LIFETIMEBOUND { return desk_.draft.marks.pins(); }

private:
    void ensure_ui();
    void begin(bool recording_active, OverlayCallbacks callbacks);
    void sync_ui_state();
    [[nodiscard]] ui::Rect shown_picture() const;  // in layout units
    [[nodiscard]] Marks::Pick picker() const;
    [[nodiscard]] bool typing() const noexcept { return doc_ != nullptr && doc_->focused() != nullptr && doc_->focused()->text_field(); }

    bool open_ = false;
    bool recording_active_ = false;
    bool include_clip_ = false;
    std::uint32_t view_width_ = 0;
    std::uint32_t view_height_ = 0;
    float dpi_scale_ = 1.0f;
    std::shared_ptr<const std::vector<std::uint8_t>> uploaded_;  // the picture the canvas holds
    bool over_bar_ = false;
    std::optional<std::uint32_t> contact_;
    platform::PointerKind contact_kind_ = platform::PointerKind::Touch;
    bool mouse_held_ = false;
    bool placed_ = false;
    Mark clicked_;

    DraftDesk desk_;
    std::string failure_;
    std::string notice_;  // stands in the bar until the next opening
    std::string told_;
    std::int64_t told_until_ns_ = 0;

    OverlayAction pending_action_ = OverlayAction::None;
    OverlayCallbacks callbacks_;

    std::unique_ptr<ui::Document> doc_;
    std::shared_ptr<ui::FontSet> fonts_;
    std::unique_ptr<ui::Painter> painter_;
    std::unique_ptr<ui::CanvasRenderer> canvas_;
    rhi::Device* canvas_device_ = nullptr;
    rhi::Format canvas_format_ = rhi::Format::Unknown;
    ui::DrawList backdrop_list_;
    ui::DrawList draw_list_;
};

}  // namespace jage::player::annotate
