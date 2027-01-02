#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "jage/core/lifetime.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/text_layout.hpp"

// The painter walks a laid-out document and fills a DrawList; an ImageProvider maps image sources to textures.
namespace jage::ui {

// The texts jage ui profile lays out: every element's shown text, a protected wrapper's own text never
[[nodiscard]] std::vector<const Element*> profiled_texts(const Element& root);

struct ImagePixels { std::uint32_t width = 0, height = 0; std::vector<std::uint8_t> rgba; };  // rgba: level 0, or with its mip chain after it
// A "sprite:" source (manual 13, "Sprite images"): its texture's source, its rect in texels from the top-left, border left, bottom, right, top.
inline constexpr std::string_view kSpriteSource = "sprite:";
struct SpriteImage { std::string texture; std::uint32_t x = 0, y = 0, width = 0, height = 0; float border[4] = {0, 0, 0, 0}; };
class ImageProvider {
public:
    virtual ~ImageProvider() = default;
    // a sprite source resolves to its whole texture, which sprite() cuts
    [[nodiscard]] virtual bool resolve(std::string_view source, TextureRef& out, ImagePixels* pixels) = 0;  // pixels: filled when the renderer asks for an upload
    [[nodiscard]] virtual bool sprite(std::string_view source, SpriteImage& out) { (void)source; (void)out; return false; }
};

// The caret at its final position, on whole device pixels (manual 13, "Caret").
[[nodiscard]] Rect caret_rect(float x, float y, float line_height, float pixels_per_point, bool right_to_left = false) noexcept;

class Painter {
public:
    // `shared`: a text scratch the painter lays text out with (it outlives the painter); null: the painter owns one.
    explicit Painter(std::shared_ptr<FontSet> fonts, TextScratch* shared = nullptr) : fonts_(std::move(fonts)), shared_scratch_(shared) {}
    void set_image_provider(std::shared_ptr<ImageProvider> p) { images_ = std::move(p); }
    [[nodiscard]] const FontSet& fonts() const noexcept { return *fonts_; }
    [[nodiscard]] FontSet& fonts() noexcept { return *fonts_; }
    // The measure function for Document::set_measure: text sizes from the font set.
    [[nodiscard]] MeasureFunction measure() const;
    // The caret locator for Document::set_caret_locator: the unit at a click from the pens of the element's last layout.
    [[nodiscard]] Document::CaretLocator caret_locator() const;
    // Paints the document into the list (cleared first).
    void paint(const Document& doc, DrawList& out);
    [[nodiscard]] std::size_t text_blocks_cached() const noexcept { return text_cache_.size(); }
    // The last paint's text elements, and of them those whose newest text waits for glyphs or a face (drawn absent or as before).
    [[nodiscard]] std::size_t texts_painted() const noexcept { return texts_painted_; }
    [[nodiscard]] std::size_t texts_waiting() const noexcept { return texts_waiting_; }
    // When the shared font set advanced, did a waiting text of this paint get its last rectangle?
    [[nodiscard]] bool text_became_ready();
    // A replacement device has its own page uploads. Check even the last complete blocks against them.
    void forget_drawn_text() { text_cache_.clear(); tooltip_valid_ = false; }
    [[nodiscard]] std::size_t glyphs_drawn() const noexcept { return glyphs_drawn_; }  // glyph quads with pixels the last paint drew
    [[nodiscard]] std::size_t texts_shaped() const noexcept { return texts_shaped_; }  // non-empty texts shaped across measure and paint for the last painted frame
    // The capacity of the working copies kept between texts (spare runs, measure, probe and ellipsis blocks); an element's own entries not included.
    [[nodiscard]] std::size_t working_bytes() const noexcept;
    // All the text memory it keeps: the working copies, every element's entries, measures and shaped runs with their texts, and the tooltip's.
    [[nodiscard]] std::size_t kept_text_bytes() const noexcept;
    // The text memory it keeps for one element: its latest and drawn blocks, its measures, its shaped runs and their texts.
    [[nodiscard]] std::size_t kept_text_bytes(const Element& e) const noexcept;
    // How often a measure took a free entry of its element, and a new text was shaped into the spare runs in place.
    [[nodiscard]] std::uint64_t free_entries_taken() const noexcept { return free_entries_taken_; }
    [[nodiscard]] std::uint64_t spare_refills() const noexcept { return spare_refills_; }
    [[nodiscard]] TextStyle text_style_of(const Element& e, float max_width) const;
    // The same into `out`, whose strings keep their capacity.
    void text_style_of(const Element& e, float max_width, TextStyle& out) const;
    // the document's pixels a point (Document::set_pixel_grid): text blocks round up to its pixels; paint takes it from the document
    void set_pixel_grid(float pixels_per_point) noexcept { pixel_grid_ = pixels_per_point; }

private:
    // A text drawn whole or not at all: the last complete block and the newest layout.
    struct CacheEntry {
        std::string text; TextStyle style; float width = -1;
        TextBlock block, latest;
        std::uint64_t used = 0, revision = 0;
        float grid = 0;
        mutable float align_shift = 0;  // the block's x in the content box at the last paint (alignment)
        bool has_block = false, waiting = false, reported = false, placeholder = false;
        const Element* placed_text = nullptr;
        std::weak_ptr<const void> life;
        [[nodiscard]] bool hidden_plate(const Document& doc) const noexcept;
    };
    void paint_element(const Element& e, DrawList& out, bool focused, bool sorted = false);  // sorted: the context around it needs no order by z-index
    void paint_self(const Element& e, DrawList& out, bool with_clip, float box_opacity);
    struct Fade {
        float top = 0, bottom = 0, edge = 0;
        float at(float middle) const;
    } fade_;
    const CacheEntry& block_for(const Element& e, float max_width) JAGE_LIFETIMEBOUND;
    void take_complete(CacheEntry& c, const Element& e);
    std::shared_ptr<FontSet> fonts_;
    std::shared_ptr<ImageProvider> images_;
    std::map<std::uint64_t, CacheEntry> text_cache_;
    // shared measure and paint cache: width-independent shaped runs plus laid-out blocks per width
    struct ShapedEntry { std::string text; TextStyle style; ShapedText shaped; std::uint64_t used = 0; };
    // an entry not asked for in the last two frames is free: a new measure of the element lays out into it
    struct MeasureEntry { std::string text; TextStyle style; MeasureResult result; TextBlock block; std::uint64_t revision = 0; std::uint64_t used = 0; bool free = false; };
    struct EllipsisEntry { TextStyle style; TextBlock block; std::uint64_t revision = 0; };
    mutable std::map<std::uint64_t, ShapedEntry> shaped_cache_;
    mutable std::map<std::uint64_t, std::vector<MeasureEntry>> measure_cache_;
    mutable std::vector<EllipsisEntry> ellipsis_cache_;
    mutable std::size_t measured_faces_ = 0;  // a face added later measures again
    mutable std::uint64_t face_revision_ = 0;  // a face read since measures and lays out again
    mutable bool blocks_stale_ = false;
    // an element's last size measured with every face read: a changed text keeps it while a face is being read
    struct LastSize { MeasureResult result; std::uint64_t used = 0; };
    mutable std::map<std::uint64_t, LastSize> last_size_;
    std::string tooltip_text_;
    TextStyle tooltip_style_;
    TextBlock tooltip_block_;
    std::uint64_t tooltip_revision_ = 0;
    bool tooltip_valid_ = false;
    void check_faces() const;
    // Measures of a document nothing paints pile up under the ids of removed elements: past `forget_at_` those go.
    void forget_removed(const Element& e) const;
    mutable std::size_t forget_at_ = 256;
    void invalidate_text_blocks();
    [[nodiscard]] ShapedText shaped_for(std::uint64_t id, const std::string& text, const TextStyle& style) const;
    [[nodiscard]] const TextBlock& ellipsis_for(const TextStyle& style) const JAGE_LIFETIMEBOUND;
    [[nodiscard]] TextScratch& scratch() const noexcept { return shared_scratch_ != nullptr ? *shared_scratch_ : own_scratch_; }
    TextScratch* shared_scratch_ = nullptr;
    mutable TextScratch own_scratch_;
    // kept between calls so a new text reuses their capacity
    mutable ShapedText spare_shaped_, tooltip_shaped_;
    mutable TextBlock measure_block_, ellipsis_block_, probe_block_, best_block_;
    mutable TextStyle measure_style_, block_style_, tooltip_text_style_;
    mutable SpriteImage sprite_;  // the sprite a measure or a paint asks for: its string keeps its capacity
    std::string probe_text_;
    std::vector<std::size_t> cuts_;
    mutable std::uint64_t free_entries_taken_ = 0, spare_refills_ = 0;
    std::map<std::uint64_t, std::uint8_t> clip_warned_;  // per element: bit 1 rotated rounded clip, bit 2 depth > 2
    std::uint64_t frame_ = 0;
    std::size_t texts_painted_ = 0, texts_waiting_ = 0, glyphs_drawn_ = 0, texts_shaped_ = 0;
    mutable std::size_t pending_shapes_ = 0;
    float pixel_grid_ = 0;
};

}  // namespace jage::ui
