#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "jage/assets/font.hpp"
#include "jage/assets/glyph_list.hpp"
#include "jage/assets/glyph_pages.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/text/rtl.hpp"
#include "jage/ui/style.hpp"

// Text layout: a UTF-8 paragraph becomes lines of glyph quads (layout pixels; the renderer scales the SDF).
namespace jage::ui {

// A texture page of glyphs a face rasterised on demand: R8 signed distance fields or RGBA8 colour bitmaps.
struct GlyphPage {
    std::uint32_t width = 0, height = 0;
    bool color = false;
    std::vector<std::uint8_t> pixels;
    std::uint32_t version = 0;                      // bumped whenever a glyph is written
    std::uint32_t shelf_y = 0, shelf_height = 0, cursor_x = 0;
};

// Where a drawable glyph sits: its atlas entry, the texture holding it and the em size it was drawn for.
struct GlyphRef {
    const assets::AtlasGlyph* glyph = nullptr;
    std::uint64_t texture_key = 0;
    std::uint32_t texture_width = 0, texture_height = 0;
    float pixel_size = 0;      // pixels per em of the bitmap
    bool color = false;
    bool pending = false;      // rasterised on a job, not placed yet: the glyph keeps its advance and draws no quad
    std::uint16_t id = 0;      // the glyph in its face
    std::uint32_t instance = 0;  // variable font instance index in the face (0: base/default)
    std::uint64_t seq = 0;     // the page change that wrote its rectangle (0: none, or a derived page)
};

// A bitmap of a pixel glyph in a colour page; left and top are screen pixels from the glyph's origin on the baseline (y down).
struct PixelPart { std::uint64_t texture_key = 0; std::uint32_t texture_width = 0, texture_height = 0, x = 0, y = 0, width = 0, height = 0; int left = 0, top = 0; };
// A pixel glyph at whole pixels to the cell: the face and the rim around it, white with the mask in alpha.
struct PixelGlyph { PixelPart fill, rim; };

// When a missing glyph or face is made (manual 13, "Glyph pages").
enum class GlyphClock : std::uint8_t { Fixed, Wall };

// While one lives on its thread a paint lays text out: on a Fixed clock a glyph first missed there is rasterised at once.
class PaintScope {
public:
    PaintScope() noexcept;
    ~PaintScope();
    PaintScope(const PaintScope&) = delete;
    PaintScope& operator=(const PaintScope&) = delete;
};

// A test's fault (the player's JAGE_PLAYER_HOLD_UI_GLYPHS): while on, glyphs and face reads asked on a wall clock wait unsubmitted.
void hold_glyph_jobs(bool on) noexcept;
// A test's fault (the player's JAGE_PLAYER_DELAY_UI_FACE_READ_MS): every face file read on a job takes this much longer.
void delay_face_reads(std::uint32_t ms) noexcept;

// Bytes of derived pages a face takes, and all faces of the process together (manual 13, "Glyph pages").
inline constexpr std::size_t kGlyphPageFaceBudget = static_cast<std::size_t>(assets::kGlyphSetMaxBytes);
inline constexpr std::size_t kGlyphPageProcessBudget = std::size_t{128} << 20;
static_assert(kGlyphPageProcessBudget >= kGlyphPageFaceBudget);
struct GlyphPageBudget { std::size_t face = kGlyphPageFaceBudget, process = kGlyphPageProcessBudget; };
// The budget glyph pages are held to (adopted sets and on-demand pages); a test lowers it and returns the one it got.
GlyphPageBudget set_glyph_page_budget(GlyphPageBudget budget) noexcept;
[[nodiscard]] GlyphPageBudget glyph_page_budget() noexcept;
// The bytes of live glyph pages (adopted sets and on-demand pages) held across all living faces of the process.
[[nodiscard]] std::size_t glyph_pages_adopted_bytes() noexcept;

// While one lives on its thread every set runs on a Fixed clock (a picture).
class PictureScope {
public:
    PictureScope() noexcept;
    ~PictureScope();
    PictureScope(const PictureScope&) = delete;
    PictureScope& operator=(const PictureScope&) = delete;
};

// A picture's Fixed rules on this thread for the player's load (faces read inline, glyphs rasterised by a settle), counted apart:
// GlyphStats::faces_read_at_load and rasterised_at_load, never as a picture's.
class LoadScope {
public:
    LoadScope() noexcept;
    ~LoadScope();
    LoadScope(const LoadScope&) = delete;
    LoadScope& operator=(const LoadScope&) = delete;
};

// One change of a set's pages a device copies.
enum class GlyphPageChange : std::uint8_t { Rect, NewPage, Derived, Gone };  // Gone: every page of the face
struct GlyphPageEvent { std::uint64_t seq = 0; std::uint32_t face = 0, page = 0, x = 0, y = 0, width = 0, height = 0; GlyphPageChange change = GlyphPageChange::Rect; bool color = false; };
struct GlyphQueue;
struct GlyphRequest;
struct GlyphRaster;
struct PixelMasks;
struct TextBlock;
struct ShapedData;
class FontSet;

// Width-independent shaped runs of a text (shared across measure widths and paint; lay out one ShapedText on one thread at a time).
struct ShapedText {
    std::shared_ptr<const ShapedData> data;
    [[nodiscard]] bool valid() const noexcept { return data != nullptr; }
    [[nodiscard]] bool face_pending() const noexcept;
    [[nodiscard]] std::size_t unit_count() const noexcept;
    [[nodiscard]] float prefix_width(std::size_t units) const noexcept;
    [[nodiscard]] std::size_t bytes() const noexcept;  // capacity its runs hold
    [[nodiscard]] bool holds_over_cap() const noexcept;  // its arrays have room beyond twice kTextScratchCap: a text over the cap made them
};

// A device's view of one set's page changes. A glyph is ready to draw once every feed of its set recorded its rectangle.
class GlyphFeed {
public:
    ~GlyphFeed();
    GlyphFeed(const GlyphFeed&) = delete;
    GlyphFeed& operator=(const GlyphFeed&) = delete;
    // The changes since the last take, in sequence order.
    void take(std::vector<GlyphPageEvent>& out);
    // Every change up to `seq` is recorded in a list submitted before the next draw.
    void recorded(std::uint64_t seq);

private:
    friend class FontSet;
    friend struct GlyphQueue;
    explicit GlyphFeed(std::shared_ptr<GlyphQueue> queue) noexcept : queue_(std::move(queue)) {}
    std::shared_ptr<GlyphQueue> queue_;
    std::uint64_t cursor_ = 0, recorded_ = 0;
};
struct GlyphStats {
    std::uint64_t rasterised_inline = 0;     // glyphs rasterised on the calling thread (a Fixed clock, a settle without a pool)
    std::uint64_t rasterised_on_jobs = 0;    // glyphs rasterised on background jobs
    std::uint64_t rasterised_in_layout = 0;  // glyphs rasterised inside a layout on a Wall clock: 0 by construction
    std::uint64_t faces_read_inline = 0;     // fallback faces read on the calling thread
    std::uint64_t faces_read_on_jobs = 0;    // fallback faces read on background jobs
    std::uint64_t faces_read_in_layout = 0;  // font files read inside a layout on a Wall clock: 0 by construction
    std::uint64_t glyphs_from_sets = 0;      // glyphs a page set brought
    std::uint64_t placed = 0;                // glyphs placed from jobs
    std::uint64_t rasterised_at_paint = 0;   // glyphs first missed in a paint on a Fixed clock, rasterised there
    std::uint64_t pending_at_paint = 0;      // touches by a paint on a Fixed clock of a glyph requested before it: an error
    std::uint64_t rasterised_for_pictures = 0;  // glyphs rasterised on the calling thread for a picture (a PictureScope): apart from the above
    std::uint64_t faces_read_for_pictures = 0;  // fallback faces read on the calling thread for a picture
    std::uint64_t texts_shaped = 0;             // non-empty texts shaped through shape_text / layout_text
    std::uint64_t glyphs_refused_budget = 0;    // glyphs left missing because an on-demand page passed a budget
    std::uint64_t rasterised_at_load = 0;       // glyphs rasterised on the loading thread by the player's load (a LoadScope)
    std::uint64_t faces_read_at_load = 0;       // fallback faces read or joined on the loading thread by the player's load
};

class FontFace {
public:
    std::string family;               // "Roboto", "NotoNaskhArabic"
    std::vector<std::string> languages;  // lower-case BCP 47 prefixes the face serves ("ja", "zh-hant"): it leads for Han text of that language
    assets::FontAtlas atlas;          // SDF atlas header (pixel_size, radius, metrics) and the prebuilt glyphs, by code point
    std::uint64_t texture_key = 0;    // the renderer's key for the prebuilt atlas
    std::uint32_t id = 0;             // 1 + the index in the set; keys of the dynamic pages derive from it
    std::unordered_map<std::uint64_t, float> kerning_index;  // atlas.kerning by key, built by FontSet::add; the first entry of a key wins
    float color_pixel_size = 64;      // pixels per em of colour glyphs
    std::vector<std::string> scripts; // ISO 15924 codes the face is consulted for; empty: every script
    bool color_hint = false;          // a lazy face that carries colour glyphs, known before the font is read
    bool bold = false;                // the bold twin of a face (FontSet::set_bold_face)
    bool fallback = true;             // consulted in the fallback order; false: only by its family (the platform font, a bold twin)
    std::size_t bold_face = ~std::size_t{0};  // the set's index of the face's bold twin; ~0: none, bold is synthesised
    bool optical_size = false;        // select variable opsz from the drawn point size (Apple SF)
    bool apply_tracking = false;      // apply the font's trak table at the drawn point size (Apple SF)
    bool variable_weight = false;     // select variable wght from the style's font-weight (Android/variable real weights)
    std::vector<assets::VariationCoord> variation;  // fixed variation coordinates applied when the face loads

    FontFace() = default;
    ~FontFace();
    FontFace(const FontFace&) = delete;
    FontFace& operator=(const FontFace&) = delete;

    // The font behind the face, loaded on first use for a lazy face; null when it has none or cannot be read.
    [[nodiscard]] const assets::Font* font() const;
    [[nodiscard]] bool covers(char32_t cp) const;
    [[nodiscard]] bool serves(char32_t cp) const;  // the face's scripts include the character's
    [[nodiscard]] bool color_capable() const;
    // Variable instance for (point_size, font_weight) when optical_size or variable_weight is active, else the base font (instance 0).
    [[nodiscard]] std::shared_ptr<const assets::Font> instance_for(float point_size, int font_weight, std::uint32_t& instance_out) const;
    // The drawable glyph of a code point of the prebuilt atlas, else of the font (rasterised on first use).
    [[nodiscard]] GlyphRef glyph_for_code_point(char32_t cp) const JAGE_LIFETIMEBOUND;
    [[nodiscard]] GlyphRef glyph_for_id(std::uint16_t glyph, std::uint32_t instance = 0, const std::shared_ptr<const assets::Font>& instance_font = {}) const JAGE_LIFETIMEBOUND;
    // A page's texture key: the set's serial, the face and the page, so two sets on one device never share a key.
    [[nodiscard]] std::uint64_t page_key(std::size_t page) const noexcept { return 1ull << 63 | (serial_ & 0xFFFFFFull) << 32 | static_cast<std::uint64_t>(id & 0xFFFFu) << 16 | (page & 0xFFFFu); }
    [[nodiscard]] std::size_t page_count() const { std::lock_guard lock(mutex_); return pages_.size(); }
    [[nodiscard]] std::size_t page_bytes() const noexcept { return page_bytes_live_.load(std::memory_order_acquire); }
    [[nodiscard]] std::string_view counter_name() const noexcept { return counter_name_; }
    // The dynamic pages under the face's lock.
    template <class F> void visit_pages(F&& f) const { std::lock_guard lock(mutex_); for (std::size_t i = 0; i < pages_.size(); ++i) f(i, pages_[i]); }
    // A page's pixels as they are now, and the set's last page change they hold; false for a page the face lacks.
    bool snapshot_page(std::size_t page, std::vector<std::uint8_t>& pixels, std::uint32_t& width, std::uint32_t& height, bool& color, std::uint64_t& seq) const;
    // The rows of a rectangle of a page, tightly packed.
    bool page_rect(std::size_t page, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& out) const;
    [[nodiscard]] std::size_t glyphs_rasterised() const { std::lock_guard lock(mutex_); return dynamic_.size(); }

    void set_font(std::shared_ptr<const assets::Font> font) {
        std::lock_guard lock(mutex_);
        font_ = std::move(font);
        request_instance_.clear();
        var_key_instance_.clear();
        instances_.clear();
    }
    void set_source_path(std::string path) { path_ = std::move(path); }
    void set_font_hash(const core::Sha256& hash) { std::lock_guard lock(mutex_); hash_ = hash; has_hash_ = true; }
    [[nodiscard]] bool font_hash(core::Sha256& out) const { std::lock_guard lock(mutex_); out = hash_; return has_hash_; }
    [[nodiscard]] bool font_read() const { std::lock_guard lock(mutex_); return font_ != nullptr; }
    // A fallback face whose file a job is to read or reads now (a Wall clock): a layout stops at it.
    [[nodiscard]] bool awaiting_read() const;
    [[nodiscard]] const std::string& source_path() const noexcept JAGE_LIFETIMEBOUND { return path_; }
    [[nodiscard]] std::uint16_t glyph_index(char32_t cp) const;
    // A pixel face (assets::Font::pixel_cell): the cell as a fraction of the em, 0 for any other face.
    [[nodiscard]] float pixel_cell_em() const;
    // A pixel glyph's bitmaps at `cell_px` with a rim `rim_px` wide; false with `pending` set while it is made.
    [[nodiscard]] bool pixel_glyph(std::uint16_t glyph, int cell_px, int rim_px, PixelGlyph& out, bool* pending = nullptr) const;

    // The face's derived pages, whole or none; false with `error` empty: over the budget, reported as one Error.
    [[nodiscard]] bool adopt_pages(const assets::GlyphPageSet& set, std::string& error);
    // Every glyph the face gave out, for the glyph lists.
    void drawn(std::uint64_t font_id, std::vector<assets::GlyphUse>& out, bool on_demand_only = false) const;

private:
    friend class FontSet;
    struct PixelRecord { bool ok = false; PixelGlyph glyph; std::uint64_t seq = 0; };
    bool place_pixel_locked(const PixelMasks& masks, PixelGlyph& out, std::uint64_t& seq) const;
    std::uint64_t log_change(GlyphPageChange change, std::uint32_t page, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, bool color = false) const;
    mutable std::unordered_map<std::uint64_t, PixelRecord> pixel_;
    mutable std::atomic<float> pixel_em_{-1.0f};
    struct Record { assets::AtlasGlyph glyph; std::uint32_t page = 0; bool color = false; bool empty = false; bool from_set = false; std::uint64_t seq = 0; };
    static constexpr std::uint8_t kDrawn = 1, kOnDemand = 2;  // drawn_ bits: a text used it; it came from no page set
    static constexpr std::uint64_t glyph_key(std::uint32_t instance, std::uint16_t glyph) noexcept {
        return static_cast<std::uint64_t>(instance) << 16 | glyph;
    }
    // The placed glyph, never a request: null while it is on its way.
    [[nodiscard]] const Record* placed(std::uint16_t glyph, std::uint32_t instance = 0) const;
    // `drawn`: a text uses it (the glyph lists); a prefetch asks it without.
    const Record* rasterise(std::uint16_t glyph, bool& pending, bool drawn = true, std::uint32_t instance = 0, const std::shared_ptr<const assets::Font>& instance_font = {}) const JAGE_LIFETIMEBOUND;
    const Record* place_raster(std::uint16_t glyph, std::uint32_t instance, const GlyphRaster& r) const JAGE_LIFETIMEBOUND;
    bool adopt_locked(const assets::GlyphPageSet& set, std::string& error) const;
    void place_face_read(const GlyphRequest& r) const;
    void join_face_read() const;
    void note_drawn(std::uint16_t glyph, bool from_set) const;
    bool place(bool color, std::uint32_t width, std::uint32_t height, std::uint32_t& page, std::uint32_t& x, std::uint32_t& y) const;
    mutable std::mutex mutex_;
    mutable std::shared_ptr<const assets::Font> font_;
    mutable std::string path_;
    mutable bool load_tried_ = false;
    mutable std::vector<GlyphPage> pages_;
    mutable std::size_t page_bytes_ = 0;
    mutable std::atomic<std::size_t> page_bytes_live_{0};
    mutable bool budget_warned_ = false;
    std::string_view counter_name_;
    mutable std::unordered_map<std::uint64_t, Record> dynamic_;
    mutable std::unordered_map<std::uint64_t, std::uint64_t> requested_;  // glyphs on their way: the request's sequence
    mutable std::unordered_map<std::uint64_t, std::uint32_t> request_instance_;  // quantized (opsz, wght) -> instance id
    mutable std::unordered_map<std::uint64_t, std::uint32_t> var_key_instance_;  // Font::variation_key() -> instance id
    mutable std::vector<std::shared_ptr<const assets::Font>> instances_;  // index (id - 1) -> variable Font instance
    mutable std::unordered_map<std::uint64_t, std::uint8_t> pixel_requested_;  // pixel glyphs on their way, by glyph, cell and rim
    mutable bool face_requested_ = false;
    mutable std::shared_ptr<GlyphRequest> ahead_;  // FontSet::read_ahead's read, until the first use
    mutable core::Sha256 hash_;
    mutable bool has_hash_ = false;
    mutable std::vector<std::uint8_t> drawn_;  // per glyph: 1 once given out
    std::shared_ptr<GlyphQueue> queue_;        // the set's
    std::size_t index_ = 0;
    std::uint64_t serial_ = 0;                 // the set's
    std::uint64_t held_hash_ = 0;              // of the bytes FontSet::hold_font read it from
    std::size_t held_bytes_ = 0;               // 0: no face of hold_font
    std::uint32_t users_ = 0, unheld_frames_ = 0;
    bool gone_ = false;                        // its font went: the place waits for the next one
    friend bool fill_pending(TextBlock& block, const FontSet& fonts);
};

// A set of faces in fallback order: the first face that covers a character renders it.
class FontSet {
public:
    [[nodiscard]] std::size_t add(std::string_view family, assets::FontAtlas atlas);
    // A face that rasterises its glyphs on demand from `font` (pixel_size and radius of its SDF) and shapes text with its GSUB and GPOS.
    [[nodiscard]] std::size_t add_font(std::string_view family, std::shared_ptr<const assets::Font> font, float pixel_size, std::span<const std::string_view> languages = {});
    // A font with its users counted: the same family and bytes give the face they gave before, else a new one; npos and `error` when they are no font.
    [[nodiscard]] std::size_t hold_font(std::string_view family, std::span<const std::uint8_t> bytes, float pixel_size, std::string& error);
    // Increments the refcount of an already-held face matching family and pixel_size; npos when none is held.
    [[nodiscard]] std::size_t hold_existing_font(std::string_view family, float pixel_size);
    // Registers a font parsed off the calling thread (or reuses an identical held face) with its users counted.
    [[nodiscard]] std::size_t hold_parsed_font(std::string_view family, std::shared_ptr<const assets::Font> font, std::uint64_t bytes_hash, std::size_t byte_count, float pixel_size);
    // One user of hold_font less; false for a face nobody holds. Without users the face stays kFontKeptFrames frames.
    bool release_font(std::size_t face);
    static constexpr std::uint32_t kFontKeptFrames = 120;
    // Main thread, once a frame: frees font, glyphs and pages of the held faces whose users went that long ago; how many.
    std::size_t drop_unheld();
    // The same from a file read on the first use of the face: at once on a Fixed clock, on a background job on a Wall clock (a fallback face).
    [[nodiscard]] std::size_t add_file(std::string_view family, std::string_view path, float pixel_size, std::span<const std::string_view> languages = {});
    // A project font: its file read now (at load, never inside a layout); npos and `error` when it does not read.
    [[nodiscard]] std::size_t add_font_file(std::string_view family, std::string_view path, float pixel_size, std::string& error);
    // Main thread, between frames: a face of add_font_file whose file changed takes the font read from it; its glyphs and pages start anew
    // and every text lays out again. False for another face, or when it holds these bytes already.
    bool replace_font(std::size_t face, std::shared_ptr<const assets::Font> font, const core::Sha256& hash);

    FontSet();
    ~FontSet();
    FontSet(const FontSet&) = delete;
    FontSet& operator=(const FontSet&) = delete;
    void set_clock(GlyphClock clock) noexcept;
    // The set's clock; Fixed on a thread inside a PictureScope.
    [[nodiscard]] GlyphClock clock() const noexcept;
    // The page set of a face whose file a job reads: the set's source fills `out` from the face's path, font, hash and raster params.
    using SetSource = std::function<bool(const std::string& path, const assets::Font& font, const core::Sha256& hash, const assets::GlyphPageParams& params, assets::GlyphPageSet& out)>;
    void set_page_source(SetSource source);
    // Main thread, once a frame: finished jobs placed in request order (a job not finished holds those after it).
    void place_finished();
    // Every request finished and placed: inline without a started pool, else waiting for the jobs.
    void settle();
    // Requests not placed yet: jobs and their results, never elements.
    [[nodiscard]] std::size_t pending() const;
    // Glyphs placed whose pixels a feed has not recorded yet, each once.
    [[nodiscard]] std::size_t unrecorded() const;
    // pending() and unrecorded() under one lock: distinct glyphs, and a face file being read as one.
    [[nodiscard]] std::size_t waiting() const;
    // Main thread: background jobs read the files of these families' faces before a text needs them; false without a started pool.
    // A text takes a read that is done and else reads the file itself. A set with a page source keeps its own reads.
    bool read_ahead(std::span<const std::string_view> families);
    // Main thread: a face whose file did not read and is there now is read on its next use; false when there is none (an engine part that came).
    bool retry_unread_faces();
    // What is pending, by face: "NotoSansSC (3 glyphs, its file)", never a text.
    [[nodiscard]] std::string pending_names() const;
    [[nodiscard]] GlyphStats stats() const;
    // A number no other set in the process has: the page keys carry it.
    [[nodiscard]] std::uint64_t serial() const noexcept { return serial_; }
    // A device's feed of the page changes from now on; the pages already there it takes whole (snapshot_page).
    [[nodiscard]] std::shared_ptr<GlyphFeed> attach_feed(bool pages_taken_whole = false) const;
    // Page changes up to this are recorded by every feed: glyphs written by them draw. Without a feed every placed glyph draws.
    [[nodiscard]] std::uint64_t ready_seq() const noexcept;
    // Rises when a glyph is placed or a face becomes readable; the face revision only with the latter (caches of sizes key on it).
    [[nodiscard]] std::uint64_t revision() const noexcept;
    [[nodiscard]] std::uint64_t face_revision() const noexcept;
    void note_late_face() noexcept;  // a face was added after texts were laid out: the face revision rises
    // Counts the touches of a face that is not read yet: a layout that sees it rise reserves one line.
    [[nodiscard]] std::uint64_t face_misses() const noexcept;
    // Records a Fixed-clock paint touching pending glyphs from a reused block (without re-shaping).
    void record_pending_at_paint(std::uint64_t glyphs) const noexcept;
    // Records one non-empty text shaping on this set.
    void record_text_shaped() const noexcept;
    // Asks a glyph of a face ahead of its first layout (the per-user list at load); a face not read yet is read first.
    void prefetch(std::size_t face, std::uint16_t glyph);
    // The records of a glyph list whose font is a face of the set by its hash (known before the read for a named default face): prefetched.
    void prefetch(std::span<const assets::GlyphUse> uses);
    // The glyphs every face with a known file hash gave out, sorted.
    [[nodiscard]] std::vector<assets::GlyphUse> drawn(bool on_demand_only = false) const;
    [[nodiscard]] std::size_t count() const noexcept { return faces_.size(); }
    [[nodiscard]] std::size_t page_bytes() const noexcept;
    void record_profiler_counters() const noexcept;
    [[nodiscard]] FontFace& face(std::size_t i) noexcept JAGE_LIFETIMEBOUND { return *faces_[i]; }
    [[nodiscard]] const FontFace& face(std::size_t i) const noexcept JAGE_LIFETIMEBOUND { return *faces_[i]; }
    [[nodiscard]] std::size_t find_family(std::string_view family) const noexcept;  // npos when absent; "system-ui" is "system"
    // Makes `bold` the bold twin of `regular`: font-weight 600 and above draws it for every character it covers.
    void set_bold_face(std::size_t regular, std::size_t bold) noexcept;
    // The bold twin of a face, npos when it has none.
    [[nodiscard]] std::size_t bold_of(std::size_t face) const noexcept;
    // The face for Han text of a language ("ja", "zh-Hant", "zh-TW"): the best prefix match of the faces' languages, or npos.
    [[nodiscard]] std::size_t find_language(std::string_view language) const noexcept;
    // A language's own fallback faces, tried after the style's family, before the set's order and the Han language face (manual 13); empty clears it.
    void set_language_order(std::string_view language, std::vector<std::size_t> faces);
    // The order of the best prefix match ("ru" serves "ru-RU"), empty when none; `tag` (optional) receives the matched tag.
    [[nodiscard]] std::span<const std::size_t> language_order(std::string_view language, std::string_view* tag = nullptr) const noexcept JAGE_LIFETIMEBOUND;
    // The face and glyph for a code point of the prebuilt atlases, preferring `preferred` (a family index or npos).
    [[nodiscard]] bool glyph(char32_t cp, std::size_t preferred, std::size_t& face_out, const assets::AtlasGlyph*& glyph_out) const noexcept;
    [[nodiscard]] float kerning(std::size_t face, char32_t left, char32_t right) const noexcept;  // atlas pixels
private:
    std::size_t push(std::unique_ptr<FontFace> f);
    void place(std::size_t i, std::unique_ptr<FontFace> f);
    void replace(std::size_t i, std::unique_ptr<FontFace> f);  // `f` for a face that glyph jobs and devices know
    std::shared_ptr<GlyphQueue> queue_;
    std::uint64_t serial_ = 0;
    std::vector<std::unique_ptr<FontFace>> faces_;
    std::vector<std::pair<std::string, std::vector<std::size_t>>> language_orders_;
};

struct GlyphQuad {
    float x, y, w, h;          // layout pixels, top-left origin
    float u0, v0, u1, v1;      // texture coordinates
    std::uint32_t face;        // index into the FontSet
    char32_t code_point;
    int unit;                  // logical unit index in the source text (caret mapping)
    std::uint64_t texture_key = 0;  // the page holding the glyph
    bool color = false;        // an RGBA bitmap (emoji) drawn as an image, not a signed distance field
    float pen_x = 0, base_y = 0;  // the glyph's origin on its baseline, layout pixels
    std::uint16_t glyph = 0;   // the glyph in its face
    std::uint32_t instance = 0;  // variable font instance index in the face (0: base/default)
    bool pending = false;      // on its way: no rectangle yet, its position and advance known (fill_pending writes the rest)
    float embolden = 0;        // layout pixels the distance field's edge moves out by: a synthesised bold
};
struct TextLine { float x, y, width, height, baseline; std::size_t first_glyph, glyph_count; int first_unit, end_unit; bool rtl = false, soft_break = false; };

// A logical unit's ends on its line (manual 13, "Caret").
struct UnitPen { float left = 0, right = 0; bool rtl = false, laid = false, grapheme = false; };
// Where a caret stands: x, and the side it occupies: [x, x + width) left to right, [x - width, x) right to left.
struct CaretPlace { float x = 0; bool rtl = false; };

struct TextStyle {
    float font_size = 14;
    std::string font_family;
    float line_height = 0;     // 0: 1.25 em, negative: the face's own line spacing (line-height: font-metrics)
    float letter_spacing = 0;
    TextAlign align = TextAlign::Left;
    WhiteSpace white_space = WhiteSpace::Normal;
    OverflowWrap overflow_wrap = OverflowWrap::Normal;
    LineBreakMode line_break = LineBreakMode::Strict;
    TextDirection direction = TextDirection::Auto;
    std::string language;      // BCP 47: picks the Han face and the OpenType language system, "ja" and "zh" lines break as East Asian text
    float max_width = 0;       // 0: no wrapping
    bool rich_text = false;
    float pixel_grid = 0;      // pixels a point: a font-metrics block rounds up to the panel's whole pixels (0: to whole points)
    bool collapse_spaces = false;  // a run of spaces and tabs lays out as one space (white-space normal and nowrap of a label, not a text field)
    bool bold = false;         // font-weight 600 and above: the face's bold twin, else a bold synthesised from the regular face
    int font_weight = 0;       // CSS font-weight (100..900); 0 derives from `bold` (700 when true, 400 when false)
};

struct TextBlock {
    std::vector<GlyphQuad> glyphs;
    std::vector<TextLine> lines;
    std::vector<UnitPen> pens;        // per logical unit: the caret and the hit test read them
    float width = 0, height = 0, baseline = 0;
    bool right_to_left = false;
    bool face_pending = false;        // a face it needs is being read: one line of the style's height, width 0, no glyphs
    std::uint32_t pending_glyphs = 0; // glyphs on their way: quads with their pens and advances, no rectangle yet
    std::uint64_t seq = 0;            // the newest page change its glyphs need recorded (FontSet::ready_seq)
    float font_size = 0;
    // The caret before `unit` on the line (manual 13, "Caret").
    [[nodiscard]] CaretPlace caret(int unit, std::size_t line) const;
    [[nodiscard]] float caret_x(int unit, std::size_t line) const { return caret(unit, line).x; }
    // The line a caret before `unit` stands on: at a wrap, the next line's start unless held at the previous end.
    [[nodiscard]] std::size_t line_of(int unit, bool upstream = false) const noexcept;
    // The grapheme boundary whose caret on the line is nearest to x (a click), from the same pens; -1 for a line the block lacks.
    [[nodiscard]] int unit_at(float x, std::size_t line) const;
    // Every glyph placed and its page change recorded by every feed (a Fixed clock draws what it placed: its settle records it).
    [[nodiscard]] bool complete(const FontSet& fonts) const;
};

// Writes the rectangles of pending quads whose glyphs were placed since; true when none is pending.
bool fill_pending(TextBlock& block, const FontSet& fonts);

// A paragraph longer than this many code points releases a scratch's arrays back to room for this many at the end of the call.
inline constexpr std::size_t kTextScratchCap = 4096;

// Working memory of shape_text, layout_text and measure_text: once warm a new text no longer than those before allocates nothing.
// Not thread-safe: one per thread that lays text out; it records no result, so every call gives the plain overload's block.
class TextScratch {
public:
    TextScratch() noexcept;
    ~TextScratch();
    TextScratch(TextScratch&&) noexcept;
    TextScratch& operator=(TextScratch&&) noexcept;
    TextScratch(const TextScratch&) = delete;
    TextScratch& operator=(const TextScratch&) = delete;
    void trim() noexcept;                              // frees everything
    [[nodiscard]] std::size_t bytes() const noexcept;  // capacity held
    [[nodiscard]] std::uint64_t plans_built() const noexcept;  // lookup plans its shape scratch built

private:
    friend struct TextScratchAccess;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Shapes a paragraph without wrapping (reusable across multiple max_width layouts and paint).
[[nodiscard]] ShapedText shape_text(std::string_view text, const TextStyle& style, const FontSet& fonts);
// The same into `out`, whose runs are refilled in place when `out` is their only owner.
void shape_text(std::string_view text, const TextStyle& style, const FontSet& fonts, TextScratch& scratch, ShapedText& out);
// Wraps, orders and emits quads and pens from an already-shaped text (zero shaping calls).
[[nodiscard]] TextBlock layout_shaped_text(const ShapedText& shaped, const TextStyle& style, const FontSet& fonts);
// The same into `out`, whose vectors are cleared and refilled (their capacity is kept).
void layout_shaped_text(const ShapedText& shaped, const TextStyle& style, const FontSet& fonts, TextScratch& scratch, TextBlock& out);
// Lays a paragraph out. Missing glyphs are skipped.
[[nodiscard]] TextBlock layout_text(std::string_view text, const TextStyle& style, const FontSet& fonts);
// The same into `out`, whose vectors are cleared and refilled (their capacity is kept).
void layout_text(std::string_view text, const TextStyle& style, const FontSet& fonts, TextScratch& scratch, TextBlock& out);
// The part of a line's spare width left of it: 0, 0.5 centred, 1 right, which a right-to-left block aligned left is too.
[[nodiscard]] float align_share(TextAlign align, TextDirection direction, const TextBlock& block) noexcept;
// The advance of one line: the style's, 1.25 em, or the face's ascender to descender plus its line gap (OpenType's default line spacing; the block rounds up to a pixel)
[[nodiscard]] float line_height_of(const TextStyle& style, const FontSet& fonts);
// Width and height of a text without building quads (measure for the flexbox engine).
void measure_text(std::string_view text, const TextStyle& style, const FontSet& fonts, float& width, float& height, float& baseline, bool* face_pending = nullptr);
// The same with the caller's working memory.
void measure_text(std::string_view text, const TextStyle& style, const FontSet& fonts, TextScratch& scratch, float& width, float& height, float& baseline, bool* face_pending = nullptr);

// Adds a face from a font file (TrueType, OpenType): glyphs are rasterised when text first needs them.
[[nodiscard]] bool load_font_face(FontSet& set, std::string_view family, std::span<const std::uint8_t> font_bytes, std::span<const std::string_view> scripts, float pixel_size, std::string& error);

// The engine's default fonts (Noto Sans SC, TC, JP, KR and Thai, Noto Color Emoji, Noto Sans, Noto Sans Arabic and Hebrew), read on first
// use: the fallback chain after the faces already in the set.
struct DefaultFace {
    std::string_view family, file;
    std::span<const std::string_view> languages;  // lower case; a language or its region picks the face (`zh-hant` before `zh`)
    std::span<const std::string_view> scripts;
    bool emoji = false;
    std::string_view bold_file;  // the bold twin, empty when bold is synthesised
    std::string_view licence;    // the licence text a build ships beside it, empty for one shared with another face
    bool always = false;         // every build ships it (jage build, manual 28 "Fonts")
    std::string_view part;       // the engine part that brings it (manual 01, "Engine parts"), empty for a face of the core
};
[[nodiscard]] std::span<const DefaultFace> default_faces() noexcept;
// The default face whose regular or bold file this is, null for another file.
[[nodiscard]] const DefaultFace* default_face_of_file(std::string_view file) noexcept;
// The default face that a language's text needs (the longest matching tag), null for one the base face serves.
[[nodiscard]] const DefaultFace* default_face_of_language(std::string_view language) noexcept;
[[nodiscard]] std::string engine_font_directory();
// SDF radius for a rasterisation size: max(4, size / 8), shared by FontSet and the build's glyph stage.
[[nodiscard]] inline constexpr float default_sdf_radius(float pixel_size) noexcept { return pixel_size / 8.0f > 4.0f ? pixel_size / 8.0f : 4.0f; }
// SDF rasterisation size and radius of the default and system faces (manual 13, "Script coverage, bold and the platform font").
inline constexpr float kDefaultFaceSdfSize = 48.0f, kDefaultFaceSdfRadius = default_sdf_radius(kDefaultFaceSdfSize);
static_assert(kDefaultFaceSdfRadius == 6.0f);
// Adds every default face whose file is in the directory, in the table's order; false when none is.
// `missing` (optional) receives the files not there: a tool that reads the full library reports them.
[[nodiscard]] bool load_default_fonts(FontSet& set, std::string& error, std::string_view directory = {}, std::vector<std::string>* missing = nullptr, float pixel_size = kDefaultFaceSdfSize);
// Adds Latin, Greek and Cyrillic script coverage to the NotoSansSC face in `set`, as script UI uses it.
void add_noto_sc_latin_scripts(FontSet& set);
// The family of the platform's UI font: `font-family: system` (or `system-ui`) draws with it, else with the set's faces.
inline constexpr std::string_view kSystemFamily = "system";
[[nodiscard]] float project_sdf_size(const core::json::Value& settings, std::vector<std::string>& issues);
struct SystemFontOptions {
    bool real_weights = true;  // use the platform font's wght axis when present
    float pixel_size = kDefaultFaceSdfSize;
};
// `base` with the `ui.system_font_weights` of a project's or a profile's `ui` settings over it; a value that is no boolean is named in `issues`.
[[nodiscard]] SystemFontOptions system_font_options_from_json(const core::json::Value& ui_settings, SystemFontOptions base, std::vector<std::string>& issues);
// The options of the project.json in the folder `root`, the defaults without one.
[[nodiscard]] SystemFontOptions project_system_font_options(std::string_view root);
// Adds the platform's UI font (platform::system_ui_font) as the family "system", read on first use, with its bold where the platform has
// one; outside the fallback order. False, and nothing added, on a platform without one.
bool add_system_font(FontSet& set);
bool add_system_font(FontSet& set, const SystemFontOptions& options);  // a set that has the family takes the options over
// "the font library <dir> lacks a, b": the text for a list `load_default_fonts` filled.
[[nodiscard]] std::string missing_default_fonts_text(std::string_view directory, const std::vector<std::string>& missing);
// The faces of the editor's chrome and of the ui commands, files of the font library: Roboto (Latin, Greek, Cyrillic) and Noto Naskh Arabic.
inline constexpr std::string_view kChromeLatinFont = "Roboto-Regular.ttf", kChromeArabicFont = "NotoNaskhArabic-Regular.ttf";

}  // namespace jage::ui
