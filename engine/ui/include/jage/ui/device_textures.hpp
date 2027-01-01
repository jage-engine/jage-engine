#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/core/json.hpp"
#include "jage/rhi/frame_uploads.hpp"
#include "jage/rhi/rhi.hpp"

namespace jage::ui {

class FontSet;
class GlyphFeed;
struct GlyphPageEvent;

// The UI's bytes a frame of play through its uploads: 256 KiB, inside the UI's 3.0 ms (manual 13, "Images"; manual 08, "Frame uploads").
inline constexpr std::uint64_t kUiUploadBytes = 256u << 10;

// The bounds of the in-place copies of repainted runtime images, outside kUiUploadBytes: a profile's `ui.image_copy_bytes_per_frame`
// and `ui.image_staging_bytes`; these defaults are desktop's and the console's, the mobile family's are a quarter (manual 13, "Images").
struct ImageCopyLimits {
    std::uint64_t copy_bytes_per_frame = 32ull << 20;
    std::uint64_t staging_bytes = 192ull << 20;
};
inline constexpr ImageCopyLimits kMobileImageCopyLimits{8ull << 20, 48ull << 20};
// The family's defaults with a project's or a profile's `ui` settings over them (`image_copy_bytes_per_frame`, `image_staging_bytes`,
// whole bytes above 0); a wrong value is named in `issues` and leaves the value before it.
[[nodiscard]] ImageCopyLimits image_copy_limits_for_family(std::string_view family) noexcept;
[[nodiscard]] ImageCopyLimits image_copy_limits_from_json(const core::json::Value& ui_settings, ImageCopyLimits base, std::vector<std::string>& issues);
// Frames without a copy after which an in-place key gives its staging back (it keeps its texture while it is shown).
inline constexpr std::uint64_t kImageStagingIdleFrames = 120;

// An image's mip levels down to 1 x 1, and the bytes of all of them as RGBA8 (manual 13, "Images").
[[nodiscard]] std::uint32_t image_mip_levels(std::uint32_t width, std::uint32_t height) noexcept;
[[nodiscard]] std::size_t image_mip_chain_bytes(std::uint32_t width, std::uint32_t height) noexcept;
// Appends levels 1 and on to `rgba` (level 0, straight alpha): each texel the alpha-weighted mean of its 2 x 2 texels; no change when the size is not level 0's.
void append_image_mips(std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& rgba);

// A device's UI textures, one per image key and glyph page, uploaded through FrameUploads (manual 13).
class DeviceTextures {
public:
    explicit DeviceTextures(rhi::Device& device, std::uint64_t bound = kUiUploadBytes) : device_(device), uploads_(device, bound), bound_(bound) {}
    ~DeviceTextures();
    DeviceTextures(const DeviceTextures&) = delete;
    DeviceTextures& operator=(const DeviceTextures&) = delete;
    [[nodiscard]] rhi::Device& device() noexcept { return device_; }

    // The pixels of `key` (RGBA8, tightly packed, level 0 or its whole mip chain): requested now with every mip, shown once recorded.
    void set_image(std::uint64_t key, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> rgba);
    // A key whose pixels are on their way (a decode): pending, so a new image draws nothing until set_image; forget drops it.
    void await(std::uint64_t key);
    void forget(std::uint64_t key);
    // An await whose decode was dropped: the key is no longer pending; a texture shown or a request with pixels stays.
    void withdraw(std::uint64_t key);
    // The keys still pending, awaits and requests with pixels.
    void pending_keys(std::vector<std::uint64_t>& out) const;
    // The pending keys for which `counted(key)` is true, without a list.
    template <class Pred>
    [[nodiscard]] std::size_t count_pending(Pred&& counted) const {
        std::size_t n = 0;
        for (const auto& [key, rq] : requests_) n += counted(key) ? 1u : 0u;
        return n;
    }
    // The awaits only: keys whose pixels a decode still has to bring.
    void awaited_keys(std::vector<std::uint64_t>& out) const;
    [[nodiscard]] rhi::TextureHandle image(std::uint64_t key) const noexcept;
    [[nodiscard]] bool has_image(std::uint64_t key) const noexcept;  // shown or requested
    [[nodiscard]] bool pending(std::uint64_t key) const noexcept;
    [[nodiscard]] bool copy_pending(std::uint64_t key) const noexcept {
        const auto it = in_place_.find(key);
        return it != in_place_.end() && it->second.staged >= 0;
    }
    [[nodiscard]] std::size_t pending() const noexcept { return requests_.size(); }
    // At the head of a UI pass's list, outside its render pass: Bounded holds the bound over every call of one device frame.
    std::uint64_t record(rhi::CommandList& list, rhi::FrameUploads::Mode mode);
    // Everything pending, recorded without the bound in a list of its own and submitted (a settle, a loading frame, an offscreen render).
    void settle();
    [[nodiscard]] std::uint64_t bound() const noexcept { return bound_; }
    // Images whose texture was recorded, over this object's life; read from any thread.
    [[nodiscard]] std::uint64_t uploaded() const noexcept { return uploaded_.load(std::memory_order_relaxed); }

    // In-place keys: a CPU runtime image repainted by the game, copied whole into the texture it keeps (manual 13, "Images").
    void set_copy_limits(const ImageCopyLimits& limits) noexcept { limits_ = limits; }
    [[nodiscard]] const ImageCopyLimits& copy_limits() const noexcept { return limits_; }
    // Stages `key`'s pixels now (rows top-down, 4 bytes per texel, or 16 as floats when `floats`, made RGBA8); the next record copies them.
    // False when the repaint is skipped at the staging cap: the texture keeps its last pixels.
    bool stage_copy(std::uint64_t key, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> bytes, bool floats);
    [[nodiscard]] bool in_place(std::uint64_t key) const noexcept { return in_place_.contains(key); }
    // The staged copies of `keys` (every key when empty), oldest first, under the copy bound; at the head of a list, outside a pass.
    void record_copies(rhi::CommandList& list, std::span<const std::uint64_t> keys = {}, bool bounded = true);
    struct ImageCopies {
        std::uint64_t bytes = 0, copies = 0, deferred = 0, skipped = 0;  // over this object's life
        std::uint64_t textures_made = 0;                                 // in-place textures created without data
        std::uint64_t staging_bytes = 0, staging_buffers = 0;            // now
    };
    [[nodiscard]] const ImageCopies& image_copies() const noexcept { return copies_; }

    // A set's glyph pages on a frame: created empty and copied in bands or by rectangle, never with data (manual 13, "Glyph pages").
    void sync_glyphs(const FontSet& fonts);
    // At load, never on a frame: the pages the set holds now created with their pixels; a set already seen is left as it is.
    void take_glyphs_at_load(const FontSet& fonts);
    // A set's prebuilt atlases, each created with its pixels once for every canvas and asked for like a page (`glyph_page`).
    void take_atlases(const FontSet& fonts);
    [[nodiscard]] bool glyphs_pending() const noexcept;
    [[nodiscard]] rhi::TextureHandle glyph_page(std::uint64_t key) const noexcept;
    struct GlyphUploads {
        std::uint64_t pages_with_data = 0;  // pages created with their pixels, at load only
        std::uint64_t unseen_pages = 0;     // pages a set held before this device's first sync on a frame, taken in bands
        std::uint64_t bands = 0;            // band copies of whole pages (pages that came after load)
        std::uint64_t pages_cleared = 0;    // pages created empty and cleared ahead of their first rectangle
        std::uint64_t rectangles = 0, bytes = 0;  // glyph rectangles asked for and their bytes
        std::uint64_t atlases = 0;          // prebuilt atlases created with their pixels
    };
    [[nodiscard]] const GlyphUploads& glyph_uploads() const noexcept { return glyph_uploads_; }

private:
    struct Request { rhi::FrameUploads::Ticket ticket = 0; std::uint32_t width = 0, height = 0; };
    void take_ready();
    struct PageTexture { rhi::TextureHandle texture; std::uint64_t since = 0; };  // since: the last page change its pixels hold
    struct GlyphSet {
        std::shared_ptr<GlyphFeed> feed;
        std::deque<std::pair<std::uint64_t, rhi::FrameUploads::Ticket>> copies;  // by page change, in order
        std::uint64_t taken = 0;
    };
    void page_with_data(const FontSet& fonts, GlyphSet& set, std::uint32_t face, std::uint32_t page);
    void page_in_bands(const FontSet& fonts, GlyphSet& set, std::uint32_t face, std::uint32_t page, std::uint64_t seq);
    void glyphs_recorded();
    std::map<std::uint64_t, GlyphSet> glyph_sets_;  // by set serial
    std::map<std::uint64_t, PageTexture> pages_;    // by page key
    std::map<std::uint64_t, rhi::TextureHandle> atlases_;  // by face key
    std::vector<rhi::TextureHandle> to_clear_;
    std::vector<rhi::TextureHandle> gone_;  // pages of a face that went, destroyed once no copy is on its way
    GlyphUploads glyph_uploads_;
    rhi::Device& device_;
    rhi::FrameUploads uploads_;
    std::uint64_t bound_ = kUiUploadBytes;
    std::map<std::uint64_t, rhi::TextureHandle> shown_;
    std::map<std::uint64_t, Request> requests_;
    std::uint64_t frame_ = ~std::uint64_t{0}, spent_ = 0;  // the device frame the bound was spent in
    std::atomic<std::uint64_t> uploaded_{0};
    struct Staging {
        rhi::BufferHandle buffer;
        std::uint64_t recorded = 0;  // the device frame of its last recorded copy
        bool ever_recorded = false;
    };
    struct InPlace {
        rhi::TextureHandle texture;  // of the current size; shown once its first copy is recorded
        bool fresh = true;           // made without data: its first copy starts from Undefined
        bool floats = false;         // the source's texels are floats: a change of the source format makes a new texture
        std::uint32_t width = 0, height = 0, pitch = 0;
        std::vector<Staging> staging;
        int staged = -1;            // the buffer holding a copy not recorded yet
        std::uint64_t order = 0;    // when it was staged: oldest first
        std::uint64_t last_copy = 0, deferred_in = ~std::uint64_t{0};
    };
    void drop_in_place(InPlace& ip);
    std::map<std::uint64_t, InPlace> in_place_;
    ImageCopyLimits limits_;
    ImageCopies copies_;
    std::uint64_t stage_order_ = 0, copy_frame_ = ~std::uint64_t{0}, copy_spent_ = 0;
    bool copied_this_frame_ = false;
};

}  // namespace jage::ui
