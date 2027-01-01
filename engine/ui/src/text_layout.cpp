// source: own, manual 13 "Text layout"
#include "jage/ui/text_layout.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>

#include "jage/jobs/jobs.hpp"

#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/json.hpp"
#include "jage/core/memory.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/sha256.hpp"
#include "jage/core/saturate.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/system_font.hpp"
#include "jage/platform/time.hpp"
#include "jage/text/language.hpp"
#include "jage/text/segmentation.hpp"
#include "jage/text/unicode.hpp"

namespace jage::ui {
namespace {
constexpr std::size_t npos = static_cast<std::size_t>(-1);
constexpr std::uint32_t kPageSize = 1024;

float scale_of(const FontFace& f, float font_size) { return f.atlas.pixel_size > 0 ? font_size / f.atlas.pixel_size : 1.0f; }

std::string lower(std::string_view s) { std::string out(s); for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a'); return out; }

// Han, kana, Hangul, Bopomofo and the CJK symbols and fullwidth forms: the characters whose face follows the language.
bool is_cjk_character(char32_t c) noexcept {
    if ((c >= 0x3000 && c <= 0x303F) || (c >= 0xFF00 && c <= 0xFFEF) || (c >= 0x2E80 && c <= 0x2FDF)) return true;
    const std::string_view s = text::script_code(c);
    return s == "Hani" || s == "Hira" || s == "Kana" || s == "Hang" || s == "Bopo";
}
bool is_kana(char32_t c) noexcept { return (c >= 0x3041 && c <= 0x30FF) || (c >= 0x31F0 && c <= 0x31FF) || (c >= 0xFF66 && c <= 0xFF9F); }
bool is_hangul(char32_t c) noexcept { return (c >= 0xAC00 && c <= 0xD7AF) || (c >= 0x1100 && c <= 0x11FF) || (c >= 0x3130 && c <= 0x318F); }
}  // namespace

// ---- requests -------------------------------------------------------------------------------------------------------

// A glyph's pixels as a raster made them, on a job or inline: placing them is the main thread's.
struct GlyphRaster {
    bool color = false;
    assets::GlyphBitmap bmp;
    assets::ColorGlyph cg;
    float advance = 0;
};

// A pixel glyph's masks at one cell and rim, made on a job or inline; placing them is the main thread's.
struct PixelMasks {
    bool ok = false, empty = false;
    int width = 0, height = 0, left = 0, top = 0;  // left and top: the masks' origin from the glyph's origin, screen pixels
    std::vector<std::uint8_t> fill, ring;
};

struct GlyphRequest {
    std::uint64_t seq = 0;
    std::size_t face = 0;
    bool face_read = false;  // the face's file, else one glyph
    bool pixel = false;      // a pixel glyph's masks at pixel_cell and pixel_rim
    int pixel_cell = 0, pixel_rim = 0;
    PixelMasks masks;
    std::uint16_t glyph = 0;
    std::uint32_t instance = 0;
    std::shared_ptr<const assets::Font> font;
    float sdf = 32, radius = 4, color_size = 64;
    std::string path;
    std::vector<assets::VariationCoord> variation;
    bool submitted = false;
    std::atomic<bool> done{false};
    GlyphRaster raster;
    std::shared_ptr<const assets::Font> loaded;
    std::string why;         // the file is of an engine part that did not come
    core::Sha256 hash;
    bool has_set = false;
    assets::GlyphPageSet set;
};

namespace {
constinit thread_local int g_paint_depth = 0;    // > 0 inside a paint
constinit thread_local int g_load_depth = 0;     // > 0 inside a LoadScope, which is a picture's depth too
constinit thread_local int g_picture_depth = 0;  // > 0 while a picture is made: a Fixed clock whatever the set's
std::atomic<std::uint64_t> g_set_serial{0};
}  // namespace

struct GlyphQueue {
    mutable std::mutex mutex;
    std::deque<std::shared_ptr<GlyphRequest>> open;  // request order
    std::vector<std::pair<std::size_t, std::uint16_t>> wanted;  // prefetches waiting for their face's read
    std::uint64_t next_seq = 1;
    FontSet::SetSource source;
    jobs::Counter counter;
    std::atomic<GlyphClock> clock{GlyphClock::Fixed};
    std::atomic<std::uint64_t> revision{0}, face_revision{0}, face_misses{0};
    std::atomic<std::uint64_t> inline_rasters{0}, job_rasters{0}, layout_rasters{0}, inline_faces{0}, job_faces{0}, layout_faces{0}, from_sets{0}, placed{0};
    std::atomic<std::uint64_t> paint_rasters{0}, paint_pending{0};
    std::atomic<std::uint64_t> picture_rasters{0}, picture_faces{0};  // made on the calling thread for a picture: apart from the above
    std::atomic<std::uint64_t> texts_shaped{0};
    std::atomic<std::uint64_t> budget_refused{0};
    std::atomic<std::uint64_t> load_rasters{0}, load_faces{0};        // made on the loading thread by the player's load
    // page changes, numbered from 1; kept only while a feed has not taken them
    std::uint64_t next_change = 1;
    std::deque<GlyphPageEvent> events;
    std::vector<GlyphFeed*> feeds;
    // per glyph placed (a derived page: its glyphs) the change that completes it, while a feed has not recorded it
    std::deque<std::pair<std::uint64_t, std::uint32_t>> arrivals;
    std::atomic<std::uint64_t> ready{~std::uint64_t{0}};
    void update_ready() {  // under mutex
        std::uint64_t r = ~std::uint64_t{0};
        for (const GlyphFeed* f : feeds) r = std::min(r, f->recorded_);
        ready.store(r, std::memory_order_release);
        while (!arrivals.empty() && arrivals.front().first <= r) arrivals.pop_front();
    }
    void arrive(std::uint64_t seq, std::uint32_t glyphs) {  // under mutex
        if (!feeds.empty() && glyphs != 0 && seq > ready.load(std::memory_order_relaxed)) arrivals.emplace_back(seq, glyphs);
    }
    [[nodiscard]] std::size_t unrecorded_glyphs() const {  // under mutex
        if (feeds.empty()) return 0;
        const std::uint64_t r = ready.load(std::memory_order_relaxed);
        std::size_t n = 0;
        for (const auto& [seq, glyphs] : arrivals) if (seq > r) n += glyphs;
        return n;
    }
};

namespace {
bool wall_clock(const GlyphQueue& q) noexcept { return g_picture_depth == 0 && q.clock.load(std::memory_order_relaxed) == GlyphClock::Wall; }
// the counter of work done on the calling thread: a picture's apart from the frame's own
std::atomic<std::uint64_t>& rasters_here(GlyphQueue& q) noexcept { return g_load_depth > 0 ? q.load_rasters : g_picture_depth > 0 ? q.picture_rasters : q.inline_rasters; }
std::atomic<std::uint64_t>& faces_here(GlyphQueue& q) noexcept { return g_load_depth > 0 ? q.load_faces : g_picture_depth > 0 ? q.picture_faces : q.inline_faces; }
}  // namespace

GlyphFeed::~GlyphFeed() {
    std::lock_guard lock(queue_->mutex);
    std::erase(queue_->feeds, this);
    queue_->update_ready();
    if (queue_->feeds.empty()) { queue_->events.clear(); queue_->arrivals.clear(); }
}

void GlyphFeed::take(std::vector<GlyphPageEvent>& out) {
    std::lock_guard lock(queue_->mutex);
    for (const GlyphPageEvent& e : queue_->events) if (e.seq > cursor_) out.push_back(e);
    cursor_ = queue_->next_change - 1;
    std::uint64_t oldest = cursor_;
    for (const GlyphFeed* f : queue_->feeds) oldest = std::min(oldest, f->cursor_);
    while (!queue_->events.empty() && queue_->events.front().seq <= oldest) queue_->events.pop_front();
}

void GlyphFeed::recorded(std::uint64_t seq) {
    std::lock_guard lock(queue_->mutex);
    if (seq <= recorded_) return;
    recorded_ = seq;
    queue_->update_ready();
}

PaintScope::PaintScope() noexcept { ++g_paint_depth; }
PaintScope::~PaintScope() { --g_paint_depth; }
PictureScope::PictureScope() noexcept { ++g_picture_depth; }
PictureScope::~PictureScope() { --g_picture_depth; }
LoadScope::LoadScope() noexcept { ++g_picture_depth; ++g_load_depth; }
LoadScope::~LoadScope() { --g_load_depth; --g_picture_depth; }

namespace {

constinit thread_local int g_layout_depth = 0;  // > 0 inside layout_text
struct InLayout { InLayout() { ++g_layout_depth; } ~InLayout() { --g_layout_depth; } InLayout(const InLayout&) = delete; InLayout& operator=(const InLayout&) = delete; };

void make_raster(const assets::Font& f, std::uint16_t gid, float sdf, float radius, float color_size, GlyphRaster& out) {
    out = GlyphRaster{};
    const float upem = static_cast<float>(f.units_per_em());
    if (f.has_color() && f.has_color_glyph(gid) && f.color_glyph(gid, color_size, out.cg) && out.cg.width > 0 && out.cg.height > 0) {
        out.color = true;
        out.advance = f.advance(gid) * (color_size / upem);
        return;
    }
    out.cg = assets::ColorGlyph{};
    if (!assets::render_sdf(f, gid, sdf, radius, out.bmp)) out.bmp = assets::GlyphBitmap{};
    out.advance = f.advance(gid) * (sdf / upem);
}

// A face's file read, its hash and its page set from the set's source.
std::atomic<std::uint32_t> g_face_read_delay_ms{0};  // a test's fault

void read_face(GlyphRequest& r, const FontSet::SetSource& source) {
    if (const std::uint32_t ms = g_face_read_delay_ms.load(std::memory_order_relaxed); ms != 0) platform::sleep_ns(static_cast<std::int64_t>(ms) * 1000000);
    std::vector<std::uint8_t> bytes;
    std::string error;
    auto f = std::make_shared<assets::Font>();
    if (!platform::exists(r.path))
        if (const DefaultFace* d = default_face_of_file(platform::file_name(r.path)); d != nullptr && !d->part.empty()) (void)core::fetch_engine_part(d->part, r.why);
    if (!platform::read_file(r.path, bytes) || !f->load(bytes, error)) return;
    r.hash = core::sha256(bytes);
    std::shared_ptr<const assets::Font> resolved = f;
    if (!r.variation.empty() && f->is_variable()) resolved = f->instantiate(r.variation);
    if (source && resolved->pixel_cell() <= 0) {
        assets::GlyphPageParams params{r.sdf, r.radius, r.color_size, kPageSize, {}};
        if (resolved->has_variation()) params.variation.assign(resolved->variation().begin(), resolved->variation().end());
        r.has_set = source(r.path, *resolved, r.hash, params, r.set);
    }
    r.loaded = std::move(resolved);
}

void make_pixel_masks(const assets::Font& font, std::uint16_t gid, int k, int rim, PixelMasks& out);

void work(GlyphRequest& r, const FontSet::SetSource& source) {
    if (r.face_read) read_face(r, source);
    else if (r.pixel && r.font) make_pixel_masks(*r.font, r.glyph, r.pixel_cell, r.pixel_rim, r.masks);
    else if (r.font) make_raster(*r.font, r.glyph, r.sdf, r.radius, r.color_size, r.raster);
}

std::atomic<bool> g_jobs_held{false};  // a test's fault: requests wait unsubmitted until it is let go

void start_job(const std::shared_ptr<GlyphQueue>& q, const std::shared_ptr<GlyphRequest>& r) {
    r->submitted = true;
    FontSet::SetSource source;
    if (r->face_read) { std::lock_guard lock(q->mutex); source = q->source; }
    jobs::JobDesc d;
    d.name = r->face_read ? "font-face-read" : r->pixel ? "pixel-glyph" : "glyph-raster";
    d.subsystem = "ui";
    d.background = true;
    d.signal = &q->counter;
    d.fn = [q, r, source = std::move(source)] {
        work(*r, source);
        (r->face_read ? q->job_faces : q->job_rasters).fetch_add(1, std::memory_order_relaxed);
        r->done.store(true, std::memory_order_release);
    };
    jobs::run(std::move(d));
}

void submit(const std::shared_ptr<GlyphQueue>& q, const std::shared_ptr<GlyphRequest>& r) {
    {
        std::lock_guard lock(q->mutex);
        r->seq = q->next_seq++;
        q->open.push_back(r);
    }
    if (!jobs::started() || g_picture_depth > 0 || g_jobs_held.load(std::memory_order_acquire)) return;  // a settle runs it: a picture's own requests inline
    start_job(q, r);
}

}  // namespace

void hold_glyph_jobs(bool on) noexcept { g_jobs_held.store(on, std::memory_order_release); }
void delay_face_reads(std::uint32_t ms) noexcept { g_face_read_delay_ms.store(ms, std::memory_order_relaxed); }

namespace {
std::atomic<std::size_t> g_face_budget{kGlyphPageFaceBudget}, g_process_budget{kGlyphPageProcessBudget}, g_adopted_bytes{0};
std::atomic<std::uint64_t> g_budget_refused{0};

std::string_view intern_face_counter_name(std::uint64_t serial, std::size_t index, std::string_view family) {
    static std::mutex mutex;
    static auto* names = new std::deque<std::string>();
    static auto* map = new std::unordered_map<std::string, std::string_view>();
    std::string safe;
    safe.reserve(family.size());
    for (const char c : family) {
        const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        safe.push_back(ok ? c : '_');
    }
    if (safe.empty()) safe = "unnamed";
    const std::string key = "s" + std::to_string(serial) + ".f" + std::to_string(index) + "." + safe;
    std::lock_guard lock(mutex);
    if (const auto it = map->find(key); it != map->end()) return it->second;
    names->push_back("ui.glyph_face." + key + ".bytes");
    const std::string_view view = names->back();
    map->emplace(key, view);
    return view;
}
}  // namespace

GlyphPageBudget set_glyph_page_budget(GlyphPageBudget budget) noexcept {
    return GlyphPageBudget{g_face_budget.exchange(budget.face, std::memory_order_acq_rel), g_process_budget.exchange(budget.process, std::memory_order_acq_rel)};
}

GlyphPageBudget glyph_page_budget() noexcept {
    return GlyphPageBudget{g_face_budget.load(std::memory_order_acquire), g_process_budget.load(std::memory_order_acquire)};
}

std::size_t glyph_pages_adopted_bytes() noexcept { return g_adopted_bytes.load(std::memory_order_acquire); }

JAGE_MEMORY_POOL("ui-glyph-pages", "ui", "adopted CPU glyph page pixel buffers", core::MemoryKind::Heap,
                 []() noexcept -> std::uint64_t { return static_cast<std::uint64_t>(jage::ui::glyph_pages_adopted_bytes()); });

// ---- faces ----------------------------------------------------------------------------------------------------------

static void report_unread(const std::string& path, const std::string& why) {
    if (why.empty()) core::emit(core::Severity::Error, "ui", "the font file " + path + " does not read: its face is left out for the rest of the run");
    else core::emit(core::Severity::Warning, "ui", "text needs " + std::string(platform::file_name(path)) + ": " + why);
}

const assets::Font* FontFace::font() const {
    std::unique_lock lock(mutex_);
    if (font_ != nullptr || path_.empty() || load_tried_) return font_.get();
    const bool ahead = ahead_ != nullptr && ahead_->done.load(std::memory_order_acquire);
    if (!ahead && queue_ != nullptr && face_requested_ && !wall_clock(*queue_)) {
        lock.unlock();
        join_face_read();
        lock.lock();
        if (font_ != nullptr || load_tried_) return font_.get();
    }
    if (!ahead && queue_ != nullptr && wall_clock(*queue_)) {
        // a fallback face is read on a job; whoever touches it meanwhile learns it is not there yet
        queue_->face_misses.fetch_add(1, std::memory_order_relaxed);
        if (!face_requested_) {
            face_requested_ = true;
            ahead_ = nullptr;
            auto r = std::make_shared<GlyphRequest>();
            r->face = index_;
            r->face_read = true;
            r->sdf = atlas.pixel_size;
            r->radius = atlas.radius;
            r->color_size = color_pixel_size;
            r->path = path_;
            r->variation = variation;
            lock.unlock();
            submit(queue_, r);
        }
        return nullptr;
    }
    load_tried_ = true;
    GlyphRequest here;
    const std::shared_ptr<GlyphRequest> begun = std::exchange(ahead_, nullptr);
    GlyphRequest& r = ahead ? *begun : here;  // a read ahead that is not done is given up: the text waits for its own
    if (!ahead) {
        r.sdf = atlas.pixel_size;
        r.radius = atlas.radius;
        r.color_size = color_pixel_size;
        r.path = path_;
        r.variation = variation;
        FontSet::SetSource source;
        if (queue_ != nullptr) { std::lock_guard qlock(queue_->mutex); source = queue_->source; }
        read_face(r, source);
        if (queue_ != nullptr) {
            faces_here(*queue_).fetch_add(1, std::memory_order_relaxed);
            if (g_layout_depth > 0) queue_->layout_faces.fetch_add(1, std::memory_order_relaxed);
        }
    }
    if (r.loaded == nullptr) {
        // never tried again: a layout does not change in the middle of a run; text goes to the next face that serves it
        report_unread(path_, r.why);
        return nullptr;
    }
    font_ = r.loaded;
    hash_ = r.hash;
    has_hash_ = true;
    std::string error;
    if (r.has_set && !adopt_locked(r.set, error) && !error.empty()) core::emit(core::Severity::Warning, "ui", "the glyph pages of " + path_ + " are not taken: " + error);
    if (queue_ != nullptr) { queue_->face_revision.fetch_add(1, std::memory_order_relaxed); queue_->revision.fetch_add(1, std::memory_order_relaxed); }
    return font_.get();
}

bool FontFace::awaiting_read() const {
    std::lock_guard lock(mutex_);
    if (ahead_ != nullptr && ahead_->done.load(std::memory_order_acquire)) return false;
    return font_ == nullptr && !path_.empty() && !load_tried_ && queue_ != nullptr && wall_clock(*queue_);
}

std::uint16_t FontFace::glyph_index(char32_t cp) const {
    if (const assets::Font* f = font()) return f->glyph_index(static_cast<std::uint32_t>(cp));
    const auto it = std::lower_bound(atlas.glyphs.begin(), atlas.glyphs.end(), cp, [](const assets::AtlasGlyph& g, char32_t c) { return g.codepoint < c; });
    return it != atlas.glyphs.end() && it->codepoint == cp ? it->glyph : static_cast<std::uint16_t>(0);
}

bool FontFace::covers(char32_t cp) const {
    if (const assets::Font* f = font()) return f->glyph_index(static_cast<std::uint32_t>(cp)) != 0;
    const auto it = std::lower_bound(atlas.glyphs.begin(), atlas.glyphs.end(), cp, [](const assets::AtlasGlyph& g, char32_t c) { return g.codepoint < c; });
    return it != atlas.glyphs.end() && it->codepoint == cp;
}

bool FontFace::serves(char32_t cp) const {
    if (scripts.empty()) return true;
    const std::string_view code = text::script_code(cp);
    for (const std::string& s : scripts) if (s == code) return true;
    return false;
}

bool FontFace::color_capable() const {
    {
        std::lock_guard lock(mutex_);
        if (font_ == nullptr && !path_.empty() && !load_tried_) return color_hint;
    }
    const assets::Font* f = font();
    return f != nullptr && f->has_color();
}

GlyphRef FontFace::glyph_for_code_point(char32_t cp) const JAGE_LIFETIMEBOUND {
    const auto it = std::lower_bound(atlas.glyphs.begin(), atlas.glyphs.end(), cp, [](const assets::AtlasGlyph& g, char32_t c) { return g.codepoint < c; });
    if (it != atlas.glyphs.end() && it->codepoint == cp) return GlyphRef{&*it, texture_key, atlas.width, atlas.height, atlas.pixel_size, false};
    if (const assets::Font* f = font()) return glyph_for_id(f->glyph_index(static_cast<std::uint32_t>(cp)));
    return {};
}

// The optical size a font size draws with: whole points up to 32, then 36, 40, 48, 56, 64, 80 and every 16 on, so an animated size makes few instances.
static float optical_step(float points) noexcept {
    const float step = points <= 32.0f ? 1.0f : points <= 40.0f ? 4.0f : points <= 64.0f ? 8.0f : 16.0f;
    return std::round(points / step) * step;
}

std::shared_ptr<const assets::Font> FontFace::instance_for(float point_size, int font_weight, std::uint32_t& instance_out) const {
    instance_out = 0;
    if (font() == nullptr) return nullptr;
    std::shared_ptr<const assets::Font> base;
    {
        std::lock_guard lock(mutex_);
        base = font_;
    }
    if (base == nullptr || !base->is_variable() || (!optical_size && !variable_weight)) return base;
    std::uint32_t opsz_q = 0;
    float opsz_val = 0.0f;
    bool set_opsz = false;
    if (optical_size && std::isfinite(point_size) && point_size > 0.0f) {
        if (const assets::VariationAxis* ax = base->find_axis(assets::kAxisOpticalSize)) {
            opsz_val = std::clamp(optical_step(point_size), ax->minimum, ax->maximum);
            opsz_q = static_cast<std::uint32_t>(core::saturate_cast<int>(std::round(opsz_val * 2.0f)));
            set_opsz = true;
        }
    }
    std::uint32_t wght_q = 0;
    float wght_val = 0.0f;
    bool set_wght = false;
    if (variable_weight && font_weight > 0) {
        if (const assets::VariationAxis* ax = base->find_axis(assets::kAxisWeight)) {
            wght_val = std::clamp(std::round(static_cast<float>(font_weight)), ax->minimum, ax->maximum);
            wght_q = static_cast<std::uint32_t>(core::saturate_cast<int>(std::round(wght_val)));
            set_wght = true;
        }
    }
    if (!set_opsz && !set_wght) return base;
    const std::uint64_t req_key = (static_cast<std::uint64_t>(opsz_q) << 32) | (static_cast<std::uint64_t>(wght_q) << 2) | (set_opsz ? 2u : 0u) | (set_wght ? 1u : 0u);
    {
        std::lock_guard lock(mutex_);
        if (const auto it = request_instance_.find(req_key); it != request_instance_.end()) {
            instance_out = it->second;
            return instance_out == 0 ? base : instances_[instance_out - 1];
        }
    }
    std::vector<assets::VariationCoord> coords(variation.begin(), variation.end());
    auto put = [&](std::uint32_t tag, float val) {
        for (assets::VariationCoord& c : coords) {
            if (c.tag == tag) { c.value = val; return; }
        }
        coords.push_back(assets::VariationCoord{tag, val});
    };
    if (set_opsz) put(assets::kAxisOpticalSize, opsz_val);
    if (set_wght) put(assets::kAxisWeight, wght_val);
    std::shared_ptr<const assets::Font> inst = base->instantiate(coords);
    const std::uint64_t vk = inst->variation_key();
    std::lock_guard lock(mutex_);
    if (vk == base->variation_key()) {
        request_instance_.emplace(req_key, 0u);
        instance_out = 0;
        return base;
    }
    if (const auto it = var_key_instance_.find(vk); it != var_key_instance_.end()) {
        instance_out = it->second;
        request_instance_.emplace(req_key, instance_out);
        return instances_[instance_out - 1];
    }
    instances_.push_back(inst);
    const std::uint32_t inst_id = static_cast<std::uint32_t>(instances_.size());
    var_key_instance_.emplace(vk, inst_id);
    request_instance_.emplace(req_key, inst_id);
    instance_out = inst_id;
    return inst;
}

GlyphRef FontFace::glyph_for_id(std::uint16_t glyph, std::uint32_t instance, const std::shared_ptr<const assets::Font>& instance_font) const JAGE_LIFETIMEBOUND {
    if (glyph == 0) return {};
    bool pending = false;
    const Record* r = rasterise(glyph, pending, true, instance, instance_font);
    if (pending) { GlyphRef ref; ref.pending = true; ref.pixel_size = atlas.pixel_size; ref.id = glyph; ref.instance = instance; return ref; }
    if (r == nullptr) return {};
    if (r->empty) return GlyphRef{&r->glyph, 0, 0, 0, r->color ? color_pixel_size : atlas.pixel_size, r->color, false, glyph, instance, 0};
    std::lock_guard lock(mutex_);
    const GlyphPage& page = pages_[r->page];
    return GlyphRef{&r->glyph, page_key(r->page), page.width, page.height, r->color ? color_pixel_size : atlas.pixel_size, r->color, false, glyph, instance, r->seq};
}

const FontFace::Record* FontFace::placed(std::uint16_t glyph, std::uint32_t instance) const {
    std::lock_guard lock(mutex_);
    const auto it = dynamic_.find(glyph_key(instance, glyph));
    return it != dynamic_.end() ? &it->second : nullptr;
}

std::uint64_t FontFace::log_change(GlyphPageChange change, std::uint32_t page, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, bool color) const {
    if (queue_ == nullptr) return 0;
    std::lock_guard lock(queue_->mutex);
    const std::uint64_t seq = queue_->next_change++;
    if (!queue_->feeds.empty()) queue_->events.push_back(GlyphPageEvent{seq, static_cast<std::uint32_t>(index_), page, x, y, width, height, change, color});
    return seq;
}

bool FontFace::snapshot_page(std::size_t page, std::vector<std::uint8_t>& pixels, std::uint32_t& width, std::uint32_t& height, bool& color, std::uint64_t& seq) const {
    std::lock_guard lock(mutex_);
    if (page >= pages_.size()) return false;
    const GlyphPage& p = pages_[page];
    pixels = p.pixels;
    width = p.width;
    height = p.height;
    color = p.color;
    seq = 0;
    if (queue_ != nullptr) { std::lock_guard qlock(queue_->mutex); seq = queue_->next_change - 1; }
    return true;
}

bool FontFace::page_rect(std::size_t page, std::uint32_t x, std::uint32_t y, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& out) const {
    std::lock_guard lock(mutex_);
    if (page >= pages_.size()) return false;
    const GlyphPage& p = pages_[page];
    const std::size_t bpp = p.color ? 4 : 1;
    if (x + width > p.width || y + height > p.height) return false;
    out.resize(static_cast<std::size_t>(width) * height * bpp);
    for (std::uint32_t row = 0; row < height; ++row)
        std::memcpy(out.data() + static_cast<std::size_t>(row) * width * bpp, p.pixels.data() + (static_cast<std::size_t>(y + row) * p.width + x) * bpp, static_cast<std::size_t>(width) * bpp);
    return true;
}

// Shelf packing on the last page of the kind; a full page starts a new one.
bool FontFace::place(bool color, std::uint32_t width, std::uint32_t height, std::uint32_t& page, std::uint32_t& x, std::uint32_t& y) const {
    if (width + 1 > kPageSize || height + 1 > kPageSize) return false;
    for (std::size_t i = pages_.size(); i-- > 0;) {
        GlyphPage& p = pages_[i];
        if (p.color != color) continue;
        if (p.cursor_x + width + 1 > p.width) { p.shelf_y += p.shelf_height + 1; p.cursor_x = 0; p.shelf_height = 0; }
        if (p.shelf_y + height + 1 <= p.height) {
            page = static_cast<std::uint32_t>(i); x = p.cursor_x; y = p.shelf_y;
            p.cursor_x += width + 1;
            p.shelf_height = std::max(p.shelf_height, height);
            return true;
        }
        break;
    }
    const std::size_t add = static_cast<std::size_t>(kPageSize) * kPageSize * (color ? 4u : 1u);
    const std::size_t face_budget = g_face_budget.load(std::memory_order_acquire);
    const std::size_t process_budget = g_process_budget.load(std::memory_order_acquire);
    std::size_t before = g_adopted_bytes.load(std::memory_order_acquire);
    bool fits = add <= face_budget && page_bytes_ <= face_budget - add;
    while (fits) {
        if (add > process_budget || before > process_budget - add) fits = false;
        else if (g_adopted_bytes.compare_exchange_weak(before, before + add, std::memory_order_acq_rel)) break;
    }
    if (!fits) {
        g_budget_refused.fetch_add(1, std::memory_order_relaxed);
        if (queue_ != nullptr) queue_->budget_refused.fetch_add(1, std::memory_order_relaxed);
        if (!budget_warned_) {
            budget_warned_ = true;
            const std::string name = path_.empty() ? family : path_;
            core::emit(core::Severity::Warning, "ui", "the glyph page of " + name + " (" + std::to_string(add) +
                       " bytes, face holds " + std::to_string(page_bytes_) + " bytes) is over the budget of " +
                       std::to_string(face_budget) + " bytes a face and " + std::to_string(process_budget) +
                       " bytes a process, which holds " + std::to_string(before) +
                       ": further glyphs of this face draw as missing");
        }
        return false;
    }
    page_bytes_ += add;
    page_bytes_live_.store(page_bytes_, std::memory_order_release);
    GlyphPage fresh;
    fresh.width = fresh.height = kPageSize;
    fresh.color = color;
    fresh.pixels.assign(add, 0);
    fresh.cursor_x = width + 1;
    fresh.shelf_height = height;
    pages_.push_back(std::move(fresh));
    page = static_cast<std::uint32_t>(pages_.size() - 1); x = 0; y = 0;
    (void)log_change(GlyphPageChange::NewPage, page, 0, 0, kPageSize, kPageSize, color);
    return true;
}

void FontFace::note_drawn(std::uint16_t gid, bool from_set) const {
    if (font_ == nullptr) return;
    if (drawn_.empty()) drawn_.assign(font_->glyph_count(), 0);
    if (std::size_t{gid} < drawn_.size()) drawn_[gid] |= from_set ? kDrawn : kDrawn | kOnDemand;
}

const FontFace::Record* FontFace::rasterise(std::uint16_t gid, bool& pending, bool drawn, std::uint32_t instance, const std::shared_ptr<const assets::Font>& instance_font) const JAGE_LIFETIMEBOUND {
    pending = false;
    if (font() == nullptr) return nullptr;
    const std::uint64_t key = glyph_key(instance, gid);
    std::unique_lock lock(mutex_);
    if (const auto it = dynamic_.find(key); it != dynamic_.end()) {
        if (drawn) note_drawn(gid, it->second.from_set);
        return &it->second;
    }
    if (drawn) note_drawn(gid, false);
    const bool wall = queue_ != nullptr && wall_clock(*queue_);
    if (requested_.contains(key)) {
        if (!wall && g_paint_depth > 0 && queue_ != nullptr) queue_->paint_pending.fetch_add(1, std::memory_order_relaxed);
        pending = true;
        return nullptr;
    }
    std::shared_ptr<const assets::Font> target = instance_font;
    if (target == nullptr) target = (instance > 0 && instance <= instances_.size()) ? instances_[instance - 1] : font_;
    if (target == nullptr) return nullptr;
    // a Fixed clock's layout leaves the miss to settle(); a paint draws what it misses at once
    if (queue_ != nullptr && (wall || (g_layout_depth > 0 && g_paint_depth == 0))) {
        // a miss: rasterised on a job, placed at the next place_finished in request order; the layout goes on from advances
        auto r = std::make_shared<GlyphRequest>();
        r->face = index_;
        r->glyph = gid;
        r->instance = instance;
        r->font = std::move(target);
        r->sdf = atlas.pixel_size;
        r->radius = atlas.radius;
        r->color_size = color_pixel_size;
        requested_[key] = 0;
        lock.unlock();
        submit(queue_, r);
        pending = true;
        return nullptr;
    }
    GlyphRaster raster;
    make_raster(*target, gid, atlas.pixel_size, atlas.radius, color_pixel_size, raster);
    if (queue_ != nullptr) {
        rasters_here(*queue_).fetch_add(1, std::memory_order_relaxed);
        if (g_paint_depth > 0) queue_->paint_rasters.fetch_add(1, std::memory_order_relaxed);
        else if (g_layout_depth > 0) queue_->layout_rasters.fetch_add(1, std::memory_order_relaxed);
    }
    lock.unlock();
    return place_raster(gid, instance, raster);
}

const FontFace::Record* FontFace::place_raster(std::uint16_t gid, std::uint32_t instance, const GlyphRaster& raster) const JAGE_LIFETIMEBOUND {
    const std::uint64_t key = glyph_key(instance, gid);
    std::lock_guard lock(mutex_);
    requested_.erase(key);
    if (const auto it = dynamic_.find(key); it != dynamic_.end()) return &it->second;
    Record rec;
    rec.glyph.glyph = gid;
    rec.glyph.advance = raster.advance;
    std::uint32_t page = 0, x = 0, y = 0;
    if (raster.color) {
        const assets::ColorGlyph& cg = raster.cg;
        if (place(true, cg.width, cg.height, page, x, y)) {
            GlyphPage& pg = pages_[page];
            for (std::uint32_t row = 0; row < cg.height; ++row) std::memcpy(pg.pixels.data() + (static_cast<std::size_t>(y + row) * pg.width + x) * 4, cg.rgba.data() + static_cast<std::size_t>(row) * cg.width * 4, static_cast<std::size_t>(cg.width) * 4);
            ++pg.version;
            rec.page = page; rec.color = true;
            rec.glyph.x = x; rec.glyph.y = y; rec.glyph.width = cg.width; rec.glyph.height = cg.height;
            rec.glyph.bearing_x = cg.bearing_x; rec.glyph.bearing_y = cg.bearing_y;
            rec.seq = log_change(GlyphPageChange::Rect, page, x, y, cg.width, cg.height);
        } else rec.empty = true;
    } else {
        const assets::GlyphBitmap& bmp = raster.bmp;
        if (bmp.width == 0 || bmp.height == 0 || !place(false, bmp.width, bmp.height, page, x, y)) rec.empty = true;
        else {
            GlyphPage& pg = pages_[page];
            for (std::uint32_t row = 0; row < bmp.height; ++row) std::memcpy(pg.pixels.data() + static_cast<std::size_t>(y + row) * pg.width + x, bmp.pixels.data() + static_cast<std::size_t>(row) * bmp.width, bmp.width);
            ++pg.version;
            rec.page = page;
            rec.glyph.x = x; rec.glyph.y = y; rec.glyph.width = bmp.width; rec.glyph.height = bmp.height;
            rec.glyph.bearing_x = bmp.bearing_x; rec.glyph.bearing_y = bmp.bearing_y;
            rec.seq = log_change(GlyphPageChange::Rect, page, x, y, bmp.width, bmp.height);
        }
    }
    if (!rec.empty && queue_ != nullptr) { std::lock_guard qlock(queue_->mutex); queue_->arrive(rec.seq, 1); }
    return &dynamic_.emplace(key, rec).first->second;
}

bool FontFace::adopt_pages(const assets::GlyphPageSet& set, std::string& error) {
    std::lock_guard lock(mutex_);
    return adopt_locked(set, error);
}

FontFace::~FontFace() {
    if (page_bytes_ != 0) {
        const std::size_t after = g_adopted_bytes.fetch_sub(page_bytes_, std::memory_order_acq_rel) - page_bytes_;
        if (!counter_name_.empty()) core::counter(counter_name_, "ui", 0);
        core::counter("ui.glyph_pages_bytes", "ui", static_cast<std::int64_t>(after));
    }
}

bool FontFace::adopt_locked(const assets::GlyphPageSet& set, std::string& error) const {
    if (!pages_.empty() || !dynamic_.empty()) { error = "the face already holds glyphs"; return false; }
    if (font_ == nullptr || set.font_glyphs != font_->glyph_count()) { error = "the set is of another font"; return false; }
    // the colour size is an input of a colour font's key only: a non-colour set is not refused for it
    if (set.page_size != kPageSize || set.sdf_size != atlas.pixel_size || set.radius != atlas.radius || (font_->has_color() && set.color_size != color_pixel_size)) { error = "the set is of other sizes"; return false; }
    std::size_t bytes = 0;
    for (const assets::GlyphPageData& d : set.pages) bytes += static_cast<std::size_t>(kPageSize) * kPageSize * d.bytes_per_pixel();
    const std::size_t face_budget = g_face_budget.load(std::memory_order_acquire), process_budget = g_process_budget.load(std::memory_order_acquire);
    std::size_t before = g_adopted_bytes.load(std::memory_order_acquire);
    bool fits = bytes <= face_budget;
    while (fits) {
        if (bytes > process_budget || before > process_budget - bytes) fits = false;
        else if (g_adopted_bytes.compare_exchange_weak(before, before + bytes, std::memory_order_acq_rel)) break;
    }
    if (!fits) {
        const std::string name = path_.empty() ? family : path_;
        core::emit(core::Severity::Error, "ui", "the glyph pages of " + name + " are not taken: " + std::to_string(set.pages.size()) + (set.pages.size() == 1 ? " page" : " pages") + " of " + std::to_string(bytes) +
                   " bytes are over the budget of " + std::to_string(face_budget) + " bytes a face and " + std::to_string(process_budget) + " bytes a process, which holds " + std::to_string(before) +
                   ": its glyphs are rasterised on demand");
        error.clear();
        return false;
    }
    page_bytes_ = bytes;
    page_bytes_live_.store(page_bytes_, std::memory_order_release);
    std::vector<std::uint64_t> page_seq;
    page_seq.reserve(set.pages.size());
    for (const assets::GlyphPageData& d : set.pages) {
        GlyphPage p;
        p.width = p.height = kPageSize;
        p.color = d.kind == assets::GlyphPageKind::Color;
        p.pixels.assign(static_cast<std::size_t>(kPageSize) * kPageSize * d.bytes_per_pixel(), 0);
        std::memcpy(p.pixels.data(), d.pixels.data(), d.pixels.size());
        p.version = 1;
        p.cursor_x = d.cursor_x;
        p.shelf_y = d.shelf_y;
        p.shelf_height = d.shelf_height;
        pages_.push_back(std::move(p));
        page_seq.push_back(log_change(GlyphPageChange::Derived, static_cast<std::uint32_t>(pages_.size() - 1), 0, 0, kPageSize, kPageSize, pages_.back().color));
    }
    for (const assets::GlyphPageRecord& g : set.records) {
        Record rec;
        rec.glyph.glyph = g.glyph;
        rec.glyph.x = g.x; rec.glyph.y = g.y; rec.glyph.width = g.width; rec.glyph.height = g.height;
        rec.glyph.bearing_x = g.bearing_x; rec.glyph.bearing_y = g.bearing_y; rec.glyph.advance = g.advance;
        rec.empty = g.page == assets::kGlyphNoPage;
        rec.from_set = true;
        rec.page = rec.empty ? 0 : g.page;
        rec.color = !rec.empty && set.pages[g.page].kind == assets::GlyphPageKind::Color;
        rec.seq = rec.empty ? 0 : page_seq[g.page];  // a device that takes the page in bands draws it once the last is recorded
        dynamic_.emplace(glyph_key(0, g.glyph), rec);
    }
    if (queue_ != nullptr) {
        std::vector<std::uint32_t> on_page(set.pages.size(), 0);
        for (const assets::GlyphPageRecord& g : set.records) if (g.page != assets::kGlyphNoPage) ++on_page[g.page];
        std::lock_guard qlock(queue_->mutex);
        for (std::size_t i = 0; i < on_page.size(); ++i) queue_->arrive(page_seq[i], on_page[i]);
    }
    if (queue_ != nullptr) queue_->from_sets.fetch_add(set.records.size(), std::memory_order_relaxed);
    return true;
}

void FontFace::drawn(std::uint64_t font_id, std::vector<assets::GlyphUse>& out, bool on_demand_only) const {
    std::lock_guard lock(mutex_);
    const std::uint8_t want = on_demand_only ? kOnDemand : kDrawn;
    for (std::size_t g = 1; g < drawn_.size(); ++g) if ((drawn_[g] & want) != 0) out.push_back(assets::GlyphUse{font_id, static_cast<std::uint16_t>(g)});
}

float FontFace::pixel_cell_em() const {
    const float known = pixel_em_.load(std::memory_order_relaxed);
    if (known >= 0.0f) return known;
    const assets::Font* f = font();
    if (f == nullptr && !path_.empty()) return 0.0f;  // not read yet: asked again once it is
    const float em = f != nullptr && f->pixel_cell() > 0 ? f->pixel_cell() / static_cast<float>(f->units_per_em()) : 0.0f;
    pixel_em_.store(em, std::memory_order_relaxed);
    return em;
}

namespace {
constexpr int kMaxPixelCellPx = 32, kMaxPixelRimPx = 32, kMaxPixelCells = 128, kMaxPixelBitmap = 1000;
}

bool FontFace::pixel_glyph(std::uint16_t gid, int cell_px, int rim_px, PixelGlyph& out, bool* pending) const {
    if (pending != nullptr) *pending = false;
    if (gid == 0 || cell_px < 1 || cell_px > kMaxPixelCellPx || rim_px < 0 || rim_px > kMaxPixelRimPx) return false;
    const assets::Font* f = font();
    if (f == nullptr || f->pixel_cell() <= 0) return false;
    const std::uint64_t key = static_cast<std::uint64_t>(gid) | static_cast<std::uint64_t>(cell_px) << 16 | static_cast<std::uint64_t>(rim_px) << 24;
    std::unique_lock lock(mutex_);
    if (const auto it = pixel_.find(key); it != pixel_.end()) { out = it->second.glyph; return it->second.ok; }
    if (queue_ != nullptr && wall_clock(*queue_)) {
        // its masks on a job, placed in request order; the text waits whole for it
        if (pending != nullptr) *pending = true;
        out = PixelGlyph{};
        if (pixel_requested_.emplace(key, std::uint8_t{1}).second) {
            auto r = std::make_shared<GlyphRequest>();
            r->face = index_;
            r->pixel = true;
            r->glyph = gid;
            r->pixel_cell = cell_px;
            r->pixel_rim = rim_px;
            r->font = font_;
            lock.unlock();
            submit(queue_, r);
        }
        return false;
    }
    PixelMasks masks;
    make_pixel_masks(*f, gid, cell_px, rim_px, masks);
    PixelRecord rec;
    rec.ok = masks.ok && place_pixel_locked(masks, rec.glyph, rec.seq);
    if (queue_ != nullptr) {
        rasters_here(*queue_).fetch_add(1, std::memory_order_relaxed);
        if (g_paint_depth > 0) queue_->paint_rasters.fetch_add(1, std::memory_order_relaxed);
    }
    const bool ok = rec.ok;
    out = rec.glyph;
    pixel_.emplace(key, std::move(rec));
    return ok;
}

namespace {
// The cells the outline covers at k pixels each, and the rim: grown by `rim` pixels square-wise, counters filled, less the cells.
void make_pixel_masks(const assets::Font& font, std::uint16_t gid, int k, int rim, PixelMasks& out) {
    out = PixelMasks{};
    assets::GlyphOutline o;
    if (!font.outline(gid, o)) return;
    const float cell = font.pixel_cell();
    int cx0 = 0x7fffffff, cy0 = 0x7fffffff, cx1 = -0x7fffffff, cy1 = -0x7fffffff;
    for (const auto& c : o.contours) for (const assets::GlyphPoint& p : c) {
        cx0 = std::min(cx0, jage::core::saturate_cast<int>(std::floor(p.x / cell))); cx1 = std::max(cx1, jage::core::saturate_cast<int>(std::ceil(p.x / cell)));
        cy0 = std::min(cy0, jage::core::saturate_cast<int>(std::floor(p.y / cell))); cy1 = std::max(cy1, jage::core::saturate_cast<int>(std::ceil(p.y / cell)));
    }
    if (cx1 <= cx0 || cy1 <= cy0) { out.ok = out.empty = true; return; }
    const int cw = cx1 - cx0, ch = cy1 - cy0;
    if (cw > kMaxPixelCells || ch > kMaxPixelCells) return;
    const int W = cw * k + 2 * rim, H = ch * k + 2 * rim;
    if (W > kMaxPixelBitmap || H > kMaxPixelBitmap) return;
    std::vector<std::uint8_t> cells(static_cast<std::size_t>(cw) * static_cast<std::size_t>(ch), 0);
    for (int cy = 0; cy < ch; ++cy) for (int cx = 0; cx < cw; ++cx) {
        const float px = (static_cast<float>(cx0 + cx) + 0.5f) * cell, py = (static_cast<float>(cy0 + cy) + 0.5f) * cell;
        int winding = 0;
        for (const auto& c : o.contours) for (std::size_t i = 0; i < c.size(); ++i) {
            const assets::GlyphPoint& a = c[i];
            const assets::GlyphPoint& b = c[(i + 1) % c.size()];
            if (a.x != b.x || a.x <= px) continue;
            if (py > std::min(a.y, b.y) && py < std::max(a.y, b.y)) winding += b.y > a.y ? 1 : -1;
        }
        cells[static_cast<std::size_t>(cy) * static_cast<std::size_t>(cw) + static_cast<std::size_t>(cx)] = winding != 0 ? 1 : 0;
    }
    const std::size_t area = static_cast<std::size_t>(W) * static_cast<std::size_t>(H);
    const auto at = [W](int r, int c) { return static_cast<std::size_t>(r) * static_cast<std::size_t>(W) + static_cast<std::size_t>(c); };
    std::vector<std::uint8_t> fill(area, 0);
    for (int r = 0; r < ch * k; ++r) for (int c = 0; c < cw * k; ++c)
        fill[at(rim + r, rim + c)] = cells[static_cast<std::size_t>(ch - 1 - r / k) * static_cast<std::size_t>(cw) + static_cast<std::size_t>(c / k)];
    std::vector<std::uint8_t> ring;
    if (rim > 0) {
        std::vector<std::uint8_t> wide(area, 0), grown(area, 0), outside(area, 0);
        for (int r = 0; r < H; ++r) for (int c = 0; c < W; ++c) {
            for (int d = -rim; d <= rim && wide[at(r, c)] == 0; ++d) if (c + d >= 0 && c + d < W && fill[at(r, c + d)] != 0) wide[at(r, c)] = 1;
        }
        for (int r = 0; r < H; ++r) for (int c = 0; c < W; ++c) {
            for (int d = -rim; d <= rim && grown[at(r, c)] == 0; ++d) if (r + d >= 0 && r + d < H && wide[at(r + d, c)] != 0) grown[at(r, c)] = 1;
        }
        std::vector<std::pair<int, int>> open;
        const auto seed = [&](int r, int c) { if (r >= 0 && r < H && c >= 0 && c < W && fill[at(r, c)] == 0 && outside[at(r, c)] == 0) { outside[at(r, c)] = 1; open.emplace_back(r, c); } };
        for (int c = 0; c < W; ++c) { seed(0, c); seed(H - 1, c); }
        for (int r = 0; r < H; ++r) { seed(r, 0); seed(r, W - 1); }
        while (!open.empty()) {
            const auto [r, c] = open.back();
            open.pop_back();
            seed(r - 1, c); seed(r + 1, c); seed(r, c - 1); seed(r, c + 1);
        }
        ring.assign(area, 0);
        for (int r = 0; r < H; ++r) for (int c = 0; c < W; ++c) ring[at(r, c)] = fill[at(r, c)] == 0 && (grown[at(r, c)] != 0 || outside[at(r, c)] == 0) ? 1 : 0;
    }
    out.ok = true;
    out.width = W;
    out.height = H;
    out.left = cx0 * k - rim;
    out.top = -(cy1 * k) - rim;
    out.fill = std::move(fill);
    out.ring = std::move(ring);
}

}  // namespace

// The masks' bitmaps into colour pages, each cut to the pixels it sets; their rectangles logged for the feeds.
bool FontFace::place_pixel_locked(const PixelMasks& m, PixelGlyph& out, std::uint64_t& seq) const {
    out = PixelGlyph{};
    seq = 0;
    if (m.empty) return true;
    const int W = m.width, H = m.height;
    const auto at = [W](int r, int c) { return static_cast<std::size_t>(r) * static_cast<std::size_t>(W) + static_cast<std::size_t>(c); };
    const auto store = [&](const std::vector<std::uint8_t>& mask, PixelPart& part) {
        int r0 = H, r1 = -1, c0 = W, c1 = -1;
        for (int r = 0; r < H; ++r) for (int c = 0; c < W; ++c) if (mask[at(r, c)] != 0) { r0 = std::min(r0, r); r1 = std::max(r1, r); c0 = std::min(c0, c); c1 = std::max(c1, c); }
        if (r1 < r0) return true;
        const std::uint32_t w = static_cast<std::uint32_t>(c1 - c0 + 1), h = static_cast<std::uint32_t>(r1 - r0 + 1);
        std::uint32_t page = 0, x = 0, y = 0;
        if (!place(true, w, h, page, x, y)) return false;
        GlyphPage& pg = pages_[page];
        for (std::uint32_t r = 0; r < h; ++r) for (std::uint32_t c = 0; c < w; ++c) {
            std::uint8_t* px = pg.pixels.data() + (static_cast<std::size_t>(y + r) * pg.width + x + c) * 4;
            const std::uint8_t v = mask[at(r0 + static_cast<int>(r), c0 + static_cast<int>(c))] != 0 ? 255 : 0;
            px[0] = px[1] = px[2] = px[3] = v;
        }
        ++pg.version;
        seq = std::max(seq, log_change(GlyphPageChange::Rect, page, x, y, w, h));
        part = PixelPart{page_key(page), pg.width, pg.height, x, y, w, h, m.left + c0, m.top + r0};
        return true;
    };
    const bool placed = store(m.fill, out.fill) && (m.ring.empty() || store(m.ring, out.rim));
    if (placed && seq != 0 && queue_ != nullptr) { std::lock_guard qlock(queue_->mutex); queue_->arrive(seq, 1); }
    return placed;
}

// ---- the set ---------------------------------------------------------------------------------------------------------

FontSet::FontSet() : queue_(std::make_shared<GlyphQueue>()), serial_(g_set_serial.fetch_add(1, std::memory_order_relaxed) + 1) {}

std::shared_ptr<GlyphFeed> FontSet::attach_feed(bool pages_taken_whole) const {
    std::shared_ptr<GlyphFeed> feed(new GlyphFeed(queue_));
    if (pages_taken_whole) {
        std::lock_guard lock(queue_->mutex);
        feed->cursor_ = feed->recorded_ = queue_->next_change - 1;
        queue_->feeds.push_back(feed.get());
        queue_->update_ready();
        return feed;
    }
    // the glyphs already on pages wait for this feed too: it records them whole first (DeviceTextures copies those pages in bands)
    std::uint32_t placed = 0;
    for (const auto& f : faces_) {
        std::lock_guard flock(f->mutex_);
        for (const auto& [glyph, rec] : f->dynamic_) placed += rec.empty ? 0u : 1u;
        for (const auto& [key, rec] : f->pixel_) placed += rec.ok && rec.seq != 0 ? 1u : 0u;
    }
    std::lock_guard lock(queue_->mutex);
    feed->cursor_ = queue_->next_change - 1;
    feed->recorded_ = 0;
    // the glyphs an earlier feed still waits for are counted already
    std::uint64_t counted = 0;
    for (const auto& [seq, glyphs] : queue_->arrivals) counted += glyphs;
    queue_->feeds.push_back(feed.get());
    if (placed > counted) queue_->arrivals.emplace_front(1, static_cast<std::uint32_t>(placed - counted));
    queue_->update_ready();
    return feed;
}

std::uint64_t FontSet::ready_seq() const noexcept { return queue_->ready.load(std::memory_order_acquire); }

FontSet::~FontSet() {
    // a job still running holds the queue, never a face: wait so no raster outlives the faces' fonts' last reader
    if (jobs::started()) jobs::wait(queue_->counter);
}

void FontSet::set_clock(GlyphClock clock) noexcept { queue_->clock.store(clock, std::memory_order_relaxed); }
GlyphClock FontSet::clock() const noexcept { return wall_clock(*queue_) ? GlyphClock::Wall : GlyphClock::Fixed; }
void FontSet::set_page_source(SetSource source) { std::lock_guard lock(queue_->mutex); queue_->source = std::move(source); }
std::uint64_t FontSet::revision() const noexcept { return queue_->revision.load(std::memory_order_relaxed); }
std::uint64_t FontSet::face_revision() const noexcept { return queue_->face_revision.load(std::memory_order_relaxed); }
void FontSet::note_late_face() noexcept { queue_->face_revision.fetch_add(1, std::memory_order_relaxed); }
std::uint64_t FontSet::face_misses() const noexcept { return queue_->face_misses.load(std::memory_order_relaxed); }
void FontSet::record_pending_at_paint(std::uint64_t glyphs) const noexcept { if (glyphs != 0) queue_->paint_pending.fetch_add(glyphs, std::memory_order_relaxed); }
void FontSet::record_text_shaped() const noexcept { queue_->texts_shaped.fetch_add(1, std::memory_order_relaxed); }

std::size_t FontSet::pending() const {
    std::lock_guard lock(queue_->mutex);
    return queue_->open.size();
}

std::size_t FontSet::unrecorded() const {
    std::lock_guard lock(queue_->mutex);
    return queue_->unrecorded_glyphs();
}

std::size_t FontSet::waiting() const {
    std::lock_guard lock(queue_->mutex);
    return queue_->open.size() + queue_->unrecorded_glyphs();
}

bool FontSet::read_ahead(std::span<const std::string_view> families) {
    if (!jobs::started()) return false;
    {
        const std::lock_guard lock(queue_->mutex);
        if (queue_->source) return true;
    }
    for (const std::unique_ptr<FontFace>& f : faces_) {
        if (std::ranges::find(families, f->family) == families.end()) continue;
        const auto r = std::make_shared<GlyphRequest>();
        {
            const std::lock_guard lock(f->mutex_);
            if (f->font_ != nullptr || f->path_.empty() || f->load_tried_ || f->face_requested_ || f->ahead_ != nullptr) continue;
            r->face = f->index_;
            r->face_read = true;
            r->sdf = f->atlas.pixel_size;
            r->radius = f->atlas.radius;
            r->color_size = f->color_pixel_size;
            r->path = f->path_;
            r->variation = f->variation;
            f->ahead_ = r;
        }
        jobs::JobDesc d;
        d.name = "font-face-ahead";
        d.subsystem = "ui";
        d.background = true;
        // no signal: a settle never waits for a face no text has asked for; the job owns all it touches
        d.fn = [q = queue_, r] {
            if (!platform::exists(r->path)) return;  // nothing is fetched ahead
            read_face(*r, {});
            r->done.store(true, std::memory_order_release);
            q->job_faces.fetch_add(1, std::memory_order_release);
        };
        jobs::run(std::move(d));
    }
    return true;
}

bool FontSet::retry_unread_faces() {
    bool any = false;
    for (const std::unique_ptr<FontFace>& f : faces_) {
        std::lock_guard lock(f->mutex_);
        if (f->font_ != nullptr || !f->load_tried_ || f->path_.empty() || !platform::exists(f->path_)) continue;
        f->load_tried_ = false;
        any = true;
    }
    if (any) {
        queue_->face_revision.fetch_add(1, std::memory_order_relaxed);
        queue_->revision.fetch_add(1, std::memory_order_relaxed);
    }
    return any;
}

std::string FontSet::pending_names() const {
    std::map<std::size_t, std::pair<std::size_t, bool>> by_face;
    {
        std::lock_guard lock(queue_->mutex);
        for (const std::shared_ptr<GlyphRequest>& r : queue_->open) {
            auto& [glyphs, file] = by_face[r->face];
            if (r->face_read) file = true;
            else ++glyphs;
        }
    }
    std::string out;
    for (const auto& [face, what] : by_face) {
        if (!out.empty()) out += ", ";
        out += face < faces_.size() ? faces_[face]->family : std::string("face ") + std::to_string(face);
        out += " (";
        if (what.first != 0) out += std::to_string(what.first) + (what.first == 1 ? " glyph" : " glyphs");
        if (what.second) out += std::string(what.first != 0 ? ", " : "") + "its file";
        out += ")";
    }
    if (const std::size_t glyphs = unrecorded(); glyphs != 0) out += std::string(out.empty() ? "" : ", ") + std::to_string(glyphs) + (glyphs == 1 ? " glyph" : " glyphs") + " not copied yet";
    return out;
}

GlyphStats FontSet::stats() const {
    const GlyphQueue& q = *queue_;
    GlyphStats s;
    s.rasterised_inline = q.inline_rasters.load(std::memory_order_relaxed);
    s.rasterised_on_jobs = q.job_rasters.load(std::memory_order_relaxed);
    s.rasterised_in_layout = q.layout_rasters.load(std::memory_order_relaxed);
    s.faces_read_inline = q.inline_faces.load(std::memory_order_relaxed);
    s.rasterised_for_pictures = q.picture_rasters.load(std::memory_order_relaxed);
    s.faces_read_for_pictures = q.picture_faces.load(std::memory_order_relaxed);
    s.rasterised_at_load = q.load_rasters.load(std::memory_order_relaxed);
    s.faces_read_at_load = q.load_faces.load(std::memory_order_relaxed);
    s.faces_read_on_jobs = q.job_faces.load(std::memory_order_relaxed);
    s.faces_read_in_layout = q.layout_faces.load(std::memory_order_relaxed);
    s.glyphs_from_sets = q.from_sets.load(std::memory_order_relaxed);
    s.placed = q.placed.load(std::memory_order_relaxed);
    s.rasterised_at_paint = q.paint_rasters.load(std::memory_order_relaxed);
    s.pending_at_paint = q.paint_pending.load(std::memory_order_relaxed);
    s.texts_shaped = q.texts_shaped.load(std::memory_order_relaxed);
    s.glyphs_refused_budget = q.budget_refused.load(std::memory_order_relaxed);
    return s;
}

void FontSet::place_finished() {
    std::vector<std::shared_ptr<GlyphRequest>> done, waiting;
    {
        std::lock_guard lock(queue_->mutex);
        // requests a held fault kept back go to the jobs once it is let go
        if (jobs::started() && g_picture_depth == 0 && !g_jobs_held.load(std::memory_order_acquire) && wall_clock(*queue_))
            for (const std::shared_ptr<GlyphRequest>& r : queue_->open) if (!r->submitted && !r->done.load(std::memory_order_acquire)) waiting.push_back(r);
        while (!queue_->open.empty() && queue_->open.front()->done.load(std::memory_order_acquire)) {
            done.push_back(std::move(queue_->open.front()));
            queue_->open.pop_front();
        }
    }
    for (const std::shared_ptr<GlyphRequest>& r : waiting) start_job(queue_, r);
    for (const std::shared_ptr<GlyphRequest>& r : done) {
        if (r->face >= faces_.size()) continue;
        const FontFace& f = *faces_[r->face];
        if (r->pixel) {
            const std::uint64_t key = static_cast<std::uint64_t>(r->glyph) | static_cast<std::uint64_t>(r->pixel_cell) << 16 | static_cast<std::uint64_t>(r->pixel_rim) << 24;
            {
                std::lock_guard lock(f.mutex_);
                f.pixel_requested_.erase(key);
                if (!f.pixel_.contains(key)) {
                    FontFace::PixelRecord rec;
                    rec.ok = r->masks.ok && f.place_pixel_locked(r->masks, rec.glyph, rec.seq);
                    f.pixel_.emplace(key, std::move(rec));
                }
            }
            queue_->placed.fetch_add(1, std::memory_order_relaxed);
            queue_->revision.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        if (!r->face_read) {
            (void)f.place_raster(r->glyph, r->instance, r->raster);
            queue_->placed.fetch_add(1, std::memory_order_relaxed);
            queue_->revision.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        f.place_face_read(*r);
    }
}

void FontFace::place_face_read(const GlyphRequest& r) const {
    {
        std::lock_guard lock(mutex_);
        if (load_tried_) return;
        load_tried_ = true;
        face_requested_ = false;
        if (r.loaded == nullptr) report_unread(path_, r.why);
    }
    if (r.loaded == nullptr) {
        // the texts that waited for it lay out again with the next face; its prefetches go
        queue_->face_revision.fetch_add(1, std::memory_order_relaxed);
        queue_->revision.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard lock(queue_->mutex);
        std::erase_if(queue_->wanted, [&](const auto& w) { return w.first == index_; });
        return;
    }
    {
        std::lock_guard lock(mutex_);
        font_ = r.loaded;
        hash_ = r.hash;
        has_hash_ = true;
        std::string error;
        if (r.has_set && !adopt_locked(r.set, error) && !error.empty()) core::emit(core::Severity::Warning, "ui", "the glyph pages of " + path_ + " are not taken: " + error);
    }
    queue_->face_revision.fetch_add(1, std::memory_order_relaxed);
    queue_->revision.fetch_add(1, std::memory_order_relaxed);
    std::vector<std::uint16_t> wanted;
    {
        std::lock_guard lock(queue_->mutex);
        for (auto it = queue_->wanted.begin(); it != queue_->wanted.end();) {
            if (it->first == index_) { wanted.push_back(it->second); it = queue_->wanted.erase(it); } else ++it;
        }
    }
    for (const std::uint16_t g : wanted) if (g < r.loaded->glyph_count()) { bool pending = false; (void)rasterise(g, pending, false); }
}

// A fixed path (a picture) that needs a face whose read is asked for on a job: it joins that read (one owner per face read).
void FontFace::join_face_read() const {
    std::shared_ptr<GlyphRequest> r;
    FontSet::SetSource source;
    {
        std::lock_guard lock(queue_->mutex);
        for (const std::shared_ptr<GlyphRequest>& o : queue_->open) if (o->face_read && o->face == index_) { r = o; break; }
        source = queue_->source;
    }
    if (r == nullptr) return;
    if (r->submitted) {
        if (jobs::started()) jobs::wait(queue_->counter);
    } else if (!r->done.load(std::memory_order_acquire)) {
        work(*r, source);
        faces_here(*queue_).fetch_add(1, std::memory_order_relaxed);
        r->done.store(true, std::memory_order_release);
    }
    {
        std::lock_guard lock(queue_->mutex);
        std::erase(queue_->open, r);
    }
    place_face_read(*r);
}

void FontSet::settle() {
    for (;;) {
        std::vector<std::shared_ptr<GlyphRequest>> unsubmitted;
        FontSet::SetSource source;
        {
            std::lock_guard lock(queue_->mutex);
            for (const std::shared_ptr<GlyphRequest>& r : queue_->open) if (!r->submitted && !r->done.load(std::memory_order_acquire)) unsubmitted.push_back(r);
            source = queue_->source;
        }
        // the requests already on jobs are joined first; the rest (no pool, a picture's own) runs here; placed in request order
        if (jobs::started()) jobs::wait(queue_->counter);
        for (const std::shared_ptr<GlyphRequest>& r : unsubmitted) {
            work(*r, source);
            (r->face_read ? faces_here(*queue_) : rasters_here(*queue_)).fetch_add(1, std::memory_order_relaxed);
            r->done.store(true, std::memory_order_release);
        }
        place_finished();
        if (pending() == 0) return;
    }
}

void FontSet::prefetch(std::size_t face, std::uint16_t glyph) {
    if (face >= faces_.size() || glyph == 0) return;
    const FontFace& f = *faces_[face];
    if (f.font() == nullptr) {
        bool requested = false;
        { std::lock_guard lock(f.mutex_); requested = f.face_requested_; }
        if (requested) { std::lock_guard lock(queue_->mutex); queue_->wanted.emplace_back(face, glyph); }
        return;
    }
    if (glyph >= f.font()->glyph_count()) return;
    bool pending = false;
    (void)f.rasterise(glyph, pending, false);  // asked ahead, not drawn: only a text's use stamps the glyph lists
}

void FontSet::prefetch(std::span<const assets::GlyphUse> uses) {
    std::map<std::uint64_t, std::size_t> by_id;
    for (std::size_t i = 0; i < faces_.size(); ++i) if (core::Sha256 h; faces_[i]->font_hash(h)) by_id.emplace(assets::glyph_font_id(h), i);
    for (const assets::GlyphUse& u : uses) if (const auto it = by_id.find(u.font); it != by_id.end()) prefetch(it->second, u.glyph);
}

std::vector<assets::GlyphUse> FontSet::drawn(bool on_demand_only) const {
    std::vector<assets::GlyphUse> out;
    for (const auto& f : faces_) {
        core::Sha256 h;
        if (f->font_hash(h)) f->drawn(assets::glyph_font_id(h), out, on_demand_only);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

std::size_t FontSet::page_bytes() const noexcept {
    std::size_t total = 0;
    for (const auto& f : faces_) total += f->page_bytes();
    return total;
}

void FontSet::record_profiler_counters() const noexcept {
    const GlyphPageBudget b = glyph_page_budget();
    core::counter("ui.glyph_pages_bytes", "ui", static_cast<std::int64_t>(g_adopted_bytes.load(std::memory_order_acquire)));
    core::counter("ui.glyph_pages_face_budget", "ui", static_cast<std::int64_t>(b.face));
    core::counter("ui.glyph_pages_process_budget", "ui", static_cast<std::int64_t>(b.process));
    core::counter("ui.glyph_pages_refused", "ui", static_cast<std::int64_t>(g_budget_refused.load(std::memory_order_relaxed)));
    for (const auto& f : faces_) {
        const std::size_t bytes = f->page_bytes();
        if (bytes != 0 && !f->counter_name_.empty()) core::counter(f->counter_name_, "ui", static_cast<std::int64_t>(bytes));
    }
}

void FontSet::place(std::size_t i, std::unique_ptr<FontFace> f) {
    f->queue_ = queue_;
    f->serial_ = serial_;
    f->index_ = i;
    f->id = static_cast<std::uint32_t>(i + 1);
    f->counter_name_ = f->gone_ ? std::string_view{} : intern_face_counter_name(f->serial_, f->index_, f->family);
    faces_[i] = std::move(f);
}

std::size_t FontSet::push(std::unique_ptr<FontFace> f) {
    faces_.emplace_back();
    place(faces_.size() - 1, std::move(f));
    return faces_.size() - 1;
}

std::size_t FontSet::add(std::string_view family, assets::FontAtlas atlas) {
    auto f = std::make_unique<FontFace>();
    f->family = std::string(family);
    f->atlas = std::move(atlas);
    f->kerning_index.reserve(f->atlas.kerning.size());
    for (const auto& [k, v] : f->atlas.kerning) f->kerning_index.emplace(k, v);
    f->texture_key = (serial_ & 0xFFFFFFull) << 40 | static_cast<std::uint64_t>((faces_.size() + 1) & 0xFFFFu) << 24 | (f->atlas.glyphs.size() & 0xFFFFFFu);
    return push(std::move(f));
}

namespace {
std::unique_ptr<FontFace> face_of(std::string_view family, std::shared_ptr<const assets::Font> font, float pixel_size) {
    auto f = std::make_unique<FontFace>();
    f->family = std::string(family);
    f->atlas.pixel_size = pixel_size;
    f->atlas.radius = default_sdf_radius(pixel_size);
    const float scale = pixel_size / static_cast<float>(font->units_per_em());
    f->atlas.ascender = font->ascender() * scale; f->atlas.descender = font->descender() * scale; f->atlas.line_gap = font->line_gap() * scale;
    f->set_font(std::move(font));
    return f;
}
}  // namespace

std::size_t FontSet::add_font(std::string_view family, std::shared_ptr<const assets::Font> font, float pixel_size, std::span<const std::string_view> languages) {
    auto f = face_of(family, std::move(font), pixel_size);
    for (const std::string_view l : languages) f->languages.push_back(lower(l));
    return push(std::move(f));
}

std::size_t FontSet::hold_existing_font(std::string_view family, float pixel_size) {
    for (std::size_t i = 0; i < faces_.size(); ++i) {
        FontFace& f = *faces_[i];
        if (!f.gone_ && f.held_bytes_ != 0 && f.family == family && f.atlas.pixel_size == pixel_size) {
            ++f.users_;
            f.unheld_frames_ = 0;
            return i;
        }
    }
    return npos;
}

std::size_t FontSet::hold_parsed_font(std::string_view family, std::shared_ptr<const assets::Font> font, std::uint64_t bytes_hash, std::size_t byte_count, float pixel_size) {
    if (font == nullptr || byte_count == 0) return npos;
    std::size_t at = faces_.size();
    for (std::size_t i = 0; i < faces_.size(); ++i) {
        FontFace& f = *faces_[i];
        if (!f.gone_ && f.held_bytes_ == byte_count && f.held_hash_ == bytes_hash && f.family == family && f.atlas.pixel_size == pixel_size) {
            ++f.users_;
            f.unheld_frames_ = 0;
            return i;
        }
        if (f.gone_ && at == faces_.size()) at = i;
    }
    auto f = face_of(family, std::move(font), pixel_size);
    f->held_hash_ = bytes_hash;
    f->held_bytes_ = byte_count;
    f->users_ = 1;
    if (at == faces_.size()) (void)push(std::move(f)); else place(at, std::move(f));
    queue_->face_revision.fetch_add(1, std::memory_order_relaxed);
    queue_->revision.fetch_add(1, std::memory_order_relaxed);
    return at;
}

std::size_t FontSet::hold_font(std::string_view family, std::span<const std::uint8_t> bytes, float pixel_size, std::string& error) {
    if (bytes.empty()) { error = "no bytes"; return npos; }
    const std::uint64_t hash = core::xxh64(bytes.data(), bytes.size());
    for (std::size_t i = 0; i < faces_.size(); ++i) {
        FontFace& f = *faces_[i];
        if (!f.gone_ && f.held_bytes_ == bytes.size() && f.held_hash_ == hash && f.family == family && f.atlas.pixel_size == pixel_size) {
            ++f.users_;
            f.unheld_frames_ = 0;
            return i;
        }
    }
    const core::LoadWait held("parsing a UI font on the frame thread", family);
    auto font = std::make_shared<assets::Font>();
    if (!font->load(bytes, error)) return npos;
    return hold_parsed_font(family, std::move(font), hash, bytes.size(), pixel_size);
}

bool FontSet::release_font(std::size_t face) {
    if (face >= faces_.size() || faces_[face]->users_ == 0) return false;
    if (--faces_[face]->users_ == 0) faces_[face]->unheld_frames_ = 0;
    return true;
}

void FontSet::replace(std::size_t i, std::unique_ptr<FontFace> f) {
    {
        // a raster still on its way belongs to the font that goes; its job ends on its own
        std::lock_guard lock(queue_->mutex);
        std::erase_if(queue_->open, [&](const std::shared_ptr<GlyphRequest>& r) { return r->face == i; });
        std::erase_if(queue_->wanted, [&](const auto& w) { return w.first == i; });
    }
    place(i, std::move(f));
    (void)faces_[i]->log_change(GlyphPageChange::Gone, 0, 0, 0, 0, 0);
}

std::size_t FontSet::drop_unheld() {
    std::size_t dropped = 0;
    for (std::size_t i = 0; i < faces_.size(); ++i) {
        FontFace& f = *faces_[i];
        if (f.held_bytes_ == 0 || f.users_ != 0 || ++f.unheld_frames_ < kFontKeptFrames) continue;
        for (auto& [language, order] : language_orders_) std::erase(order, i);
        std::erase_if(language_orders_, [](const auto& o) { return o.second.empty(); });
        for (const auto& other : faces_) if (other->bold_face == i) other->bold_face = npos;
        auto empty = std::make_unique<FontFace>();
        empty->gone_ = true;
        empty->fallback = false;
        replace(i, std::move(empty));
        ++dropped;
    }
    if (dropped != 0) {
        queue_->face_revision.fetch_add(1, std::memory_order_relaxed);
        queue_->revision.fetch_add(1, std::memory_order_relaxed);
    }
    return dropped;
}

std::size_t FontSet::add_file(std::string_view family, std::string_view path, float pixel_size, std::span<const std::string_view> languages) {
    auto f = std::make_unique<FontFace>();
    f->family = std::string(family);
    for (const std::string_view l : languages) f->languages.push_back(lower(l));
    f->atlas.pixel_size = pixel_size;
    f->atlas.radius = default_sdf_radius(pixel_size);
    f->set_source_path(std::string(path));
    return push(std::move(f));
}

std::size_t FontSet::add_font_file(std::string_view family, std::string_view path, float pixel_size, std::string& error) {
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(path, bytes)) { error = "cannot read " + std::string(path); return npos; }
    auto font = std::make_shared<assets::Font>();
    if (!font->load(bytes, error)) return npos;
    const std::size_t i = add_font(family, std::move(font), pixel_size);
    faces_[i]->set_font_hash(core::sha256(bytes));
    faces_[i]->set_source_path(std::string(path));
    return i;
}

bool FontSet::replace_font(std::size_t face, std::shared_ptr<const assets::Font> font, const core::Sha256& hash) {
    if (face >= faces_.size() || font == nullptr) return false;
    const FontFace& old = *faces_[face];
    core::Sha256 held;
    if (old.path_.empty() || !old.font_hash(held) || held == hash) return false;
    auto f = face_of(old.family, std::move(font), old.atlas.pixel_size);
    f->languages = old.languages;
    f->scripts = old.scripts;
    f->variation = old.variation;
    f->color_pixel_size = old.color_pixel_size;
    f->bold = old.bold;
    f->bold_face = old.bold_face;
    f->fallback = old.fallback;
    f->optical_size = old.optical_size;
    f->apply_tracking = old.apply_tracking;
    f->variable_weight = old.variable_weight;
    f->set_font_hash(hash);
    f->set_source_path(old.path_);
    replace(face, std::move(f));
    queue_->face_revision.fetch_add(1, std::memory_order_relaxed);
    queue_->revision.fetch_add(1, std::memory_order_relaxed);
    return true;
}

std::size_t FontSet::find_family(std::string_view family) const noexcept {
    if (family == "system-ui") family = kSystemFamily;
    for (std::size_t i = 0; i < faces_.size(); ++i) if (faces_[i]->family == family && !faces_[i]->bold && !faces_[i]->gone_) return i;
    return npos;
}

void FontSet::set_bold_face(std::size_t regular, std::size_t bold) noexcept {
    if (regular >= faces_.size() || bold >= faces_.size() || regular == bold) return;
    faces_[regular]->bold_face = bold;
    faces_[bold]->bold = true;
    faces_[bold]->fallback = false;
}

std::size_t FontSet::bold_of(std::size_t face) const noexcept { return face < faces_.size() && faces_[face]->bold_face < faces_.size() ? faces_[face]->bold_face : npos; }

namespace {
// `tag` (lower case) is the language or a prefix of it up to a '-', the language compared without case and without a copy
bool language_prefix(std::string_view language, std::string_view tag) noexcept {
    if (language.size() < tag.size() || (language.size() > tag.size() && language[tag.size()] != '-')) return false;
    for (std::size_t i = 0; i < tag.size(); ++i) { const char c = language[i]; if ((c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c) != tag[i]) return false; }
    return true;
}
}  // namespace

std::size_t FontSet::find_language(std::string_view language) const noexcept {
    std::size_t best = npos, best_len = 0;
    for (std::size_t i = 0; i < faces_.size(); ++i) for (const std::string& tag : faces_[i]->languages) {
        if (language_prefix(language, tag) && tag.size() > best_len) { best = i; best_len = tag.size(); }
    }
    return best;
}

void FontSet::set_language_order(std::string_view language, std::vector<std::size_t> faces) {
    const std::string l = lower(language);
    if (l.empty()) return;
    std::erase_if(faces, [&](std::size_t f) { return f >= faces_.size(); });
    std::erase_if(language_orders_, [&](const auto& o) { return o.first == l; });
    if (!faces.empty()) language_orders_.emplace_back(l, std::move(faces));
}

std::span<const std::size_t> FontSet::language_order(std::string_view language, std::string_view* tag) const noexcept {
    if (tag != nullptr) *tag = {};
    if (language_orders_.empty()) return {};
    const std::pair<std::string, std::vector<std::size_t>>* best = nullptr;
    for (const auto& o : language_orders_)
        if (language_prefix(language, o.first) && (best == nullptr || o.first.size() >= best->first.size())) best = &o;
    if (best == nullptr) return {};
    if (tag != nullptr) *tag = best->first;
    return best->second;
}

bool FontSet::glyph(char32_t cp, std::size_t preferred, std::size_t& face_out, const assets::AtlasGlyph*& glyph_out) const noexcept {
    auto find_in = [&](std::size_t fi) -> const assets::AtlasGlyph* {
        const std::vector<assets::AtlasGlyph>& gl = faces_[fi]->atlas.glyphs;
        const auto it = std::lower_bound(gl.begin(), gl.end(), cp, [](const assets::AtlasGlyph& g, char32_t c) { return g.codepoint < c; });
        return it != gl.end() && it->codepoint == cp ? &*it : nullptr;
    };
    if (preferred < faces_.size()) if (const assets::AtlasGlyph* g = find_in(preferred)) { face_out = preferred; glyph_out = g; return true; }
    for (std::size_t i = 0; i < faces_.size(); ++i) if (i != preferred) if (const assets::AtlasGlyph* g = find_in(i)) { face_out = i; glyph_out = g; return true; }
    return false;
}

float FontSet::kerning(std::size_t face, char32_t left, char32_t right) const noexcept {
    const FontFace& f = *faces_[face];
    const auto it = f.kerning_index.find(assets::kerning_key(left, right));
    if (it != f.kerning_index.end()) return it->second;
    if (!f.atlas.glyphs.empty() || f.atlas.pixel_size <= 0) return 0.0f;
    const assets::Font* font = f.font();
    if (font == nullptr) return 0.0f;
    const std::uint16_t l = font->glyph_index(static_cast<std::uint32_t>(left)), r = font->glyph_index(static_cast<std::uint32_t>(right));
    return l != 0 && r != 0 ? font->kerning(l, r) * (f.atlas.pixel_size / static_cast<float>(font->units_per_em())) : 0.0f;
}

CaretPlace TextBlock::caret(int unit, std::size_t line) const {
    if (line >= lines.size()) return {};
    const TextLine& l = lines[line];
    const int count = static_cast<int>(pens.size());
    for (int u = std::min(unit, l.end_unit) - 1; u >= l.first_unit && u < count; --u) {
        const UnitPen& p = pens[static_cast<std::size_t>(u)];
        if (p.laid) return p.rtl ? CaretPlace{p.left, true} : CaretPlace{p.right, false};
    }
    for (int u = std::max(unit, l.first_unit); u < l.end_unit && u < count; ++u) {
        const UnitPen& p = pens[static_cast<std::size_t>(u)];
        if (p.laid) return p.rtl ? CaretPlace{p.right, true} : CaretPlace{p.left, false};
    }
    return l.rtl ? CaretPlace{l.x + l.width, true} : CaretPlace{l.x, false};
}

std::size_t TextBlock::line_of(int unit, bool upstream) const noexcept {
    const auto past = std::upper_bound(lines.begin(), lines.end(), unit, [](int u, const TextLine& l) { return u < l.first_unit; });
    if (past == lines.begin()) return 0;
    const auto line = static_cast<std::size_t>(past - lines.begin() - 1);
    return upstream && line > 0 && lines[line].first_unit == unit && lines[line - 1].soft_break ? line - 1 : line;
}

int TextBlock::unit_at(float x, std::size_t line) const {
    if (line >= lines.size()) return -1;
    const TextLine& l = lines[line];
    int best = l.first_unit;
    float distance = std::fabs(x - caret(l.first_unit, line).x);
    for (int u = l.first_unit + 1; u <= l.end_unit; ++u) {
        if (u < l.end_unit && (static_cast<std::size_t>(u) >= pens.size() || !pens[static_cast<std::size_t>(u)].laid || !pens[static_cast<std::size_t>(u)].grapheme)) continue;
        const float d = std::fabs(x - caret(u, line).x);
        if (d < distance) { distance = d; best = u; }
    }
    // A soft line's trailing spaces share its last visible pen.
    if (l.soft_break && std::fabs(x - caret(l.end_unit, line).x) <= distance) return l.end_unit;
    return best;
}

bool TextBlock::complete(const FontSet& fonts) const {
    if (face_pending || pending_glyphs != 0) return false;
    return fonts.clock() == GlyphClock::Fixed || seq <= fonts.ready_seq();
}

bool fill_pending(TextBlock& block, const FontSet& fonts) {
    if (block.pending_glyphs == 0) return true;
    for (GlyphQuad& q : block.glyphs) {
        if (!q.pending || q.face >= fonts.count()) continue;
        const FontFace& f = fonts.face(q.face);
        const FontFace::Record* r = f.placed(q.glyph, q.instance);
        if (r == nullptr) continue;
        q.pending = false;
        --block.pending_glyphs;
        if (r->empty) { q.w = q.h = 0; continue; }
        std::uint32_t tw = 0, th = 0;
        {
            std::lock_guard lock(f.mutex_);
            tw = f.pages_[r->page].width;
            th = f.pages_[r->page].height;
        }
        const float px = r->color ? f.color_pixel_size : f.atlas.pixel_size;
        const float sc = px > 0 ? block.font_size / px : 1.0f;
        const assets::AtlasGlyph& a = r->glyph;
        q.x = q.pen_x + a.bearing_x * sc;
        q.y = q.base_y - a.bearing_y * sc;
        q.w = static_cast<float>(a.width) * sc;
        q.h = static_cast<float>(a.height) * sc;
        q.u0 = static_cast<float>(a.x) / static_cast<float>(tw);
        q.v0 = static_cast<float>(a.y) / static_cast<float>(th);
        q.u1 = static_cast<float>(a.x + a.width) / static_cast<float>(tw);
        q.v1 = static_cast<float>(a.y + a.height) / static_cast<float>(th);
        q.texture_key = f.page_key(r->page);
        q.color = r->color;
        block.seq = std::max(block.seq, r->seq);
    }
    return block.pending_glyphs == 0;
}

// ---- shaping a paragraph -------------------------------------------------------------------------------------------

namespace {

struct ParagraphGlyph { std::size_t face; GlyphRef ref; float advance, x_off, y_off; char32_t cp; int unit; float embolden = 0; };
// source: own, manual 13 "Script coverage, bold and the platform font"
constexpr float kBoldDilateEm = (151.0f - 88.0f) / (2 * 1000.0f);
constexpr float kBoldSpacingEm = (298.0f - 258.0f) / 1000.0f;
struct ClusterInfo { std::size_t first_glyph = 0, count = 0; float width = 0; };
struct Shaped {
    std::vector<ParagraphGlyph> glyphs;
    std::vector<ClusterInfo> clusters;
    std::vector<int> unit_cluster;      // per unit: its cluster, -1 for units without glyphs
    std::vector<float> unit_advance;    // per unit: the cluster's width on its first unit, a tab's width, else 0
    std::vector<std::uint8_t> cluster_start;  // per unit: 1 where a cluster starts
    std::vector<std::uint8_t> grapheme_start;  // per unit: 1 where a grapheme cluster starts
};

bool cjk_punctuation(std::string_view language) {
    const auto split = language.find_first_of("-_");
    const auto base = language.substr(0, split);
    if (split != std::string_view::npos) {
        const auto rest = language.substr(split + 1);
        const auto script = rest.substr(0, rest.find_first_of("-_"));
        if (script.size() == 4) {
            for (const auto tag : {"Hans", "Hant", "Hani", "Jpan", "Kore", "Hira", "Kana", "Hang", "Hanb", "Hrkt"})
                if (text::language_equal_ascii(script, tag)) return true;
            return false;
        }
    }
    for (const auto tag : {"zh", "ja", "ko", "yue", "cmn", "wuu", "nan", "hak", "gan", "lzh"})
        if (text::language_equal_ascii(base, tag)) return true;
    return false;
}

// The face for one grapheme cluster: colour faces for emoji, the language's own order and the language face for Han text, else the fallback order.
std::size_t pick_face(const FontSet& fonts, std::size_t preferred, std::size_t language_face, std::span<const std::size_t> language_order, bool order_leads, std::span<const char32_t> cl) {
    const char32_t base = cl[0];
    if (base == '\t') return npos;
    bool vs15 = false, vs16 = false, joined = false, keycap = false, modifier = false;
    for (const char32_t c : cl) { vs15 |= c == 0xFE0E; vs16 |= c == 0xFE0F; joined |= c == 0x200D; keycap |= c == 0x20E3; modifier |= text::emoji_properties(c).modifier; }
    const text::EmojiProperties ep = text::emoji_properties(base);
    const bool regional = base >= 0x1F1E6 && base <= 0x1F1FF;
    const bool wants_color = !vs15 && (vs16 || ep.presentation || (ep.emoji && cl.size() > 1 && (joined || keycap || modifier)) || (regional && cl.size() > 1));
    // the first candidate face not read yet is asked for and ends the search: the next one is asked only if it does not cover
    bool stop = false;
    auto covers = [&](const FontFace& f) {
        if (stop) return false;
        if (f.awaiting_read()) { (void)f.font(); stop = true; return false; }
        return f.covers(base);
    };
    if (wants_color) for (std::size_t i = 0; i < fonts.count() && !stop; ++i) { const FontFace& f = fonts.face(i); if (f.fallback && f.serves(base) && f.color_capable() && covers(f)) return i; }
    const bool han = is_cjk_character(base) && language_face != npos;
    auto usable = [&](std::size_t i) { const FontFace& f = fonts.face(i); return !f.color_capable() && f.serves(base) && covers(f); };
    if (preferred != npos && usable(preferred)) return preferred;
    if (han && !order_leads && usable(language_face)) return language_face;
    for (const std::size_t i : language_order) if (i < fonts.count() && usable(i)) return i;
    if (han && order_leads && usable(language_face)) return language_face;
    for (std::size_t i = 0; i < fonts.count(); ++i) if (fonts.face(i).fallback && usable(i)) return i;
    for (std::size_t i = 0; i < fonts.count(); ++i) { const FontFace& f = fonts.face(i); if (f.fallback && f.serves(base) && covers(f)) return i; }
    return npos;
}

// source: own, manual 13 "Script coverage, bold and the platform font"
std::size_t bold_face(const FontSet& fonts, std::size_t face, char32_t base, bool& synthesised) {
    synthesised = false;
    if (face == npos) return face;
    const FontFace& f = fonts.face(face);
    if (f.bold || f.color_capable() || f.pixel_cell_em() > 0) return face;
    if (const std::size_t twin = fonts.bold_of(face); twin != npos) {
        const FontFace& b = fonts.face(twin);
        if (b.awaiting_read()) (void)b.font();  // asked for: the layout waits for it as for a fallback face
        else if (b.covers(base)) return twin;
    }
    if (f.variable_weight) {
        if (const assets::Font* loaded = f.font(); loaded != nullptr && loaded->find_axis(assets::kAxisWeight) != nullptr) return face;
    }
    synthesised = true;
    return face;
}

bool common_script(std::string_view s) noexcept { return s == "Zyyy" || s == "Zinh" || s == "Zzzz"; }

struct GCluster { std::size_t first, last; std::size_t face; std::uint8_t parity; std::string_view script; bool synthesised = false; };

// The locals of shaping and laying out a paragraph, kept between calls by a TextScratch.
struct LayoutWork {
    std::vector<char32_t> cps;
    std::vector<int> unit_of, breaks, units, order;
    std::vector<std::uint8_t> gb, pair_gb, levels, emitted, joining;
    std::vector<GCluster> gclusters;
    std::vector<assets::ShapedGlyph> shaped;
    std::vector<float> prefix;
    std::string language, lowered;
    assets::ShapeScratch shape;
};

void shape_paragraph(const FontSet& fonts, std::size_t preferred, const text::RtlTextProcessor& proc, int begin, int end, const TextStyle& style, std::span<const std::uint8_t> collapsed, Shaped& out, LayoutWork& w) {
    JAGE_PROFILE_ZONE("text.shape", "text");
    // every per-unit array is sized before it fills: the count of allocations is the same under every growth factor
    const std::size_t units = static_cast<std::size_t>(std::max(0, end - begin));
    std::vector<char32_t>& cps = w.cps;
    std::vector<int>& unit_of = w.unit_of;
    std::vector<std::uint8_t>& joining = w.joining;
    cps.clear();
    unit_of.clear();
    joining.clear();
    cps.reserve(units);
    unit_of.reserve(units);
    joining.reserve(units);
    for (int u = begin; u < end; ++u) {
        if (proc.unit_deleted(u) || (!collapsed.empty() && collapsed[static_cast<std::size_t>(u)] != 0)) continue;
        char32_t cp = proc.unit_code_point(u);
        if (cp == '\n' || cp == '\r' || text::is_directional_formatting(cp)) continue;
        if ((proc.unit_level(u) & 1) != 0) cp = text::mirror(cp);
        cps.push_back(cp);
        unit_of.push_back(u);
        joining.push_back(static_cast<std::uint8_t>(proc.unit_joining(u)));
    }
    if (cps.empty()) return;
    // the language: the style's, else kana make Japanese and Hangul Korean
    std::string& language = w.language;
    language.assign(style.language);
    if (language.empty()) for (const char32_t c : cps) { if (is_kana(c)) { language = "ja"; break; } if (is_hangul(c)) language = "ko"; }
    const std::size_t language_face = language.empty() ? npos : fonts.find_language(language);
    std::string_view order_tag;
    const std::span<const std::size_t> language_order = language.empty() ? std::span<const std::size_t>() : fonts.language_order(language, &order_tag);
    // the order leads the Han face unless the text's language has another one than the order's tag (zh-Hant text, a "zh" order)
    const bool order_leads = !language_order.empty() && fonts.find_language(order_tag) == language_face;
    std::vector<std::uint8_t>& gb = w.gb;
    text::grapheme_boundaries(cps, gb);
    std::vector<GCluster>& gclusters = w.gclusters;
    gclusters.clear();
    gclusters.reserve(cps.size());
    const bool proportional = !cjk_punctuation(language);
    std::size_t latin = npos;
    bool sought_latin = false;
    const bool want_bold = style.bold || style.font_weight >= 600;
    const int weight = style.font_weight > 0 ? style.font_weight : (style.bold ? 700 : 400);
    for (std::size_t i = 0; i < cps.size();) {
        std::size_t j = i + 1;
        while (j < cps.size() && gb[j] == 0) ++j;
        GCluster c{i, j, pick_face(fonts, preferred, language_face, language_order, order_leads, std::span<const char32_t>(cps).subspan(i, j - i)), static_cast<std::uint8_t>(proc.unit_level(unit_of[i]) & 1), "Zyyy"};
        if (proportional && c.face != npos && std::u32string_view(U"‘’“”…·×").find(cps[i]) != std::u32string_view::npos && fonts.face(c.face).family == "NotoSansSC") {
            if (!sought_latin) { latin = fonts.find_family("NotoSans"); sought_latin = true; }
            if (latin != npos && fonts.face(latin).fallback && fonts.face(latin).serves(cps[i]) && fonts.face(latin).covers(cps[i])) c.face = latin;
        }
        if (want_bold) c.face = bold_face(fonts, c.face, cps[i], c.synthesised);
        for (std::size_t k = i; k < j; ++k) { const std::string_view s = text::script_code(cps[k]); if (!common_script(s)) { c.script = s; break; } }
        gclusters.push_back(c);
        out.grapheme_start[static_cast<std::size_t>(unit_of[i])] = 1;
        i = j;
    }
    // runs: consecutive clusters of one face, direction and script are shaped together (ligatures run across clusters)
    std::vector<assets::ShapedGlyph>& shaped = w.shaped;
    for (std::size_t ci = 0; ci < gclusters.size();) {
        std::size_t cj = ci + 1;
        std::string_view script = gclusters[ci].script;
        while (cj < gclusters.size() && gclusters[cj].face == gclusters[ci].face && gclusters[cj].parity == gclusters[ci].parity && gclusters[cj].synthesised == gclusters[ci].synthesised && gclusters[cj].face != npos && (common_script(gclusters[cj].script) || common_script(script) || gclusters[cj].script == script)) {
            if (common_script(script)) script = gclusters[cj].script;
            ++cj;
        }
        const std::size_t cb = gclusters[ci].first, ce = gclusters[cj - 1].last;
        const std::size_t face_index = gclusters[ci].face;
        const bool odd = gclusters[ci].parity != 0;
        if (face_index == npos) {
            for (std::size_t k = cb; k < ce; ++k) if (cps[k] == '\t') out.unit_advance[static_cast<std::size_t>(unit_of[k])] = style.font_size * 2;
            ci = cj;
            continue;
        }
        const FontFace& face = fonts.face(face_index);
        std::uint32_t inst_id = 0;
        const std::shared_ptr<const assets::Font> inst_font = face.instance_for(style.font_size, weight, inst_id);
        const assets::Font* font = inst_font.get();
        const float sc = scale_of(face, style.font_size);
        const float embolden = gclusters[ci].synthesised ? style.font_size * kBoldDilateEm : 0.0f;
        const float bold_spacing = gclusters[ci].synthesised ? style.font_size * kBoldSpacingEm : 0.0f;
        const std::span<const char32_t> run(cps.data() + cb, ce - cb);
        auto close_cluster = [&](std::size_t first_cp, std::size_t next_cp, std::size_t first_glyph) {
            ClusterInfo info;
            info.first_glyph = first_glyph;
            info.count = out.glyphs.size() - first_glyph;
            for (std::size_t g = first_glyph; g < out.glyphs.size(); ++g) info.width += out.glyphs[g].advance;
            const int index = static_cast<int>(out.clusters.size());
            out.clusters.push_back(info);
            for (std::size_t k = first_cp; k < next_cp; ++k) out.unit_cluster[static_cast<std::size_t>(unit_of[cb + k])] = index;
            out.cluster_start[static_cast<std::size_t>(unit_of[cb + first_cp])] = 1;
            out.unit_advance[static_cast<std::size_t>(unit_of[cb + first_cp])] = info.width;
        };
        if (font != nullptr) {
            assets::ShapeOptions options;
            options.script.assign(script);
            options.language = text::opentype_language(language);
            options.right_to_left = odd;
            options.ligatures = style.letter_spacing == 0;
            options.substitution = script != "Arab";
            if (script == "Arab" && std::any_of(joining.begin() + static_cast<std::ptrdiff_t>(cb), joining.begin() + static_cast<std::ptrdiff_t>(ce), [](std::uint8_t f) { return f != 0; }))
                options.joining = std::span<const std::uint8_t>(joining.data() + cb, ce - cb);
            (void)font->shape(run, options, shaped, w.shape);
            const float unit_scale = face.atlas.pixel_size / static_cast<float>(font->units_per_em());
            const float tracking_fu = face.apply_tracking && font->has_tracking() ? font->tracking(style.font_size) : 0.0f;
            for (std::size_t i = 0; i < shaped.size();) {
                std::size_t j = i;
                while (j < shaped.size() && shaped[j].cluster == shaped[i].cluster) ++j;
                const std::size_t first_cp = shaped[i].cluster;
                std::size_t next_cp = j < shaped.size() ? shaped[j].cluster : run.size();
                if (next_cp <= first_cp) next_cp = first_cp + 1;
                const std::size_t first_glyph = out.glyphs.size();
                for (std::size_t g = i; g < j; ++g) {
                    if (shaped[g].glyph == 0) continue;
                    const GlyphRef ref = face.glyph_for_id(shaped[g].glyph, inst_id, inst_font);
                    if (ref.glyph == nullptr && !ref.pending) continue;
                    const float adv_fu = shaped[g].x_advance + (shaped[g].x_advance != 0.0f ? tracking_fu : 0.0f);
                    const float advance = adv_fu * unit_scale * sc + style.letter_spacing + (shaped[g].x_advance != 0.0f ? bold_spacing : 0.0f);
                    out.glyphs.push_back(ParagraphGlyph{face_index, ref, advance, shaped[g].x_offset * unit_scale * sc, shaped[g].y_offset * unit_scale * sc, run[first_cp], unit_of[cb + first_cp], embolden});
                }
                close_cluster(first_cp, next_cp, first_glyph);
                i = j;
            }
        } else {
            char32_t previous = 0;
            for (std::size_t k = 0; k < run.size(); ++k) {
                const std::size_t first_glyph = out.glyphs.size();
                const GlyphRef ref = face.glyph_for_code_point(run[k]);
                if (ref.glyph != nullptr) {
                    float a = ref.glyph->advance * sc;
                    if (previous != 0) a += fonts.kerning(face_index, previous, run[k]) * sc;
                    if (ref.glyph->advance != 0.0f) a += bold_spacing;
                    out.glyphs.push_back(ParagraphGlyph{face_index, ref, a + style.letter_spacing, 0, 0, run[k], unit_of[cb + k], embolden});
                    previous = run[k];
                } else previous = 0;
                close_cluster(k, k + 1, first_glyph);
            }
        }
        ci = cj;
    }
    // a unit deleted into the one before it (lam-alef) shares that ligature's width (manual 13, "Caret")
    for (int u = begin + 1; u < end; ++u) {
        if (!proc.unit_deleted(u) || (!collapsed.empty() && collapsed[static_cast<std::size_t>(u)] != 0)) continue;
        int kept = u - 1;
        while (kept > begin && proc.unit_deleted(kept)) --kept;
        const int c = out.unit_cluster[static_cast<std::size_t>(kept)];
        if (proc.unit_deleted(kept) || c < 0) continue;
        out.unit_cluster[static_cast<std::size_t>(u)] = c;
        const char32_t pair[] = {proc.unit_code_point(kept), proc.unit_code_point(u)};
        std::vector<std::uint8_t>& pair_gb = w.pair_gb;
        text::grapheme_boundaries(pair, pair_gb);
        out.grapheme_start[static_cast<std::size_t>(u)] = pair_gb.size() > 1 && pair_gb[1] != 0 ? 1 : 0;
    }
}

// Greedy wrapping of one paragraph [begin, end) by the clusters' widths; appends the units where new lines start.
void wrap_paragraph(const text::RtlTextProcessor& proc, const Shaped& shaped, int begin, int end, float max_width, bool break_anywhere, std::vector<int>& breaks, std::vector<float>& prefix) {
    prefix.assign(static_cast<std::size_t>(end - begin) + 1, 0.0f);
    for (int u = begin; u < end; ++u) prefix[static_cast<std::size_t>(u - begin) + 1] = prefix[static_cast<std::size_t>(u - begin)] + shaped.unit_advance[static_cast<std::size_t>(u)];
    auto deleted = [&](int u) { return proc.unit_deleted(u); };
    auto starts_cluster = [&](int u) {
        const auto i = static_cast<std::size_t>(u);
        return shaped.grapheme_start[i] != 0 && (shaped.unit_cluster[i] < 0 || shaped.cluster_start[i] != 0);
    };
    // the width of [a, b) without trailing spaces
    auto width = [&](int a, int b) {
        int last = b - 1;
        while (last >= a && (deleted(last) || proc.unit_is_whitespace(last))) --last;
        if (last < a) return 0.0f;
        return prefix[static_cast<std::size_t>(last + 1 - begin)] - prefix[static_cast<std::size_t>(a - begin)];
    };
    // overflow-wrap: normal keeps a word wider than the line whole, so the wrap width grows to the longest unbreakable run
    if (!break_anywhere) {
        int run = begin;
        for (int u = begin + 1; u <= end; ++u) {
            if (u < end && (deleted(u) || !proc.unit_break_opportunity(u) || !starts_cluster(u))) continue;
            max_width = std::max(max_width, width(run, u));
            run = u;
        }
    }
    int line_start = begin;
    while (line_start < end) {
        int word = -1, cluster = -1, ink_end = line_start;
        for (int u = line_start + 1; u <= end; ++u) {
            if (!deleted(u - 1) && !proc.unit_is_whitespace(u - 1)) ink_end = u;
            if (u < end && (deleted(u) || !starts_cluster(u))) continue;
            const float advance = prefix[static_cast<std::size_t>(ink_end - begin)] - prefix[static_cast<std::size_t>(line_start - begin)];
            // a thousandth of a unit over is float rounding, as a text's width plus a padding, less the padding, can be a step short
            if (advance > max_width + 0.001f && cluster > line_start) break;
            if (u == end) return;
            cluster = u;
            if (proc.unit_break_opportunity(u)) word = u;
        }
        // Stop at the first overflow even inside a long word. Always admit one whole cluster.
        line_start = word >= 0 ? word : cluster;
        breaks.push_back(line_start);
    }
}

}  // namespace

namespace {
// ascender minus descender plus line gap of a face at the style's size, in pixels; negative without metrics
float face_spacing(const FontSet& fonts, std::size_t i, float font_size) {
    if (i >= fonts.count()) return -1;
    const FontFace& f = fonts.face(i);
    if (f.atlas.pixel_size > 0 && (f.atlas.ascender != 0 || f.atlas.descender != 0)) return (f.atlas.ascender - f.atlas.descender + f.atlas.line_gap) * scale_of(f, font_size);
    const assets::Font* font = f.font();
    if (font == nullptr || font->units_per_em() == 0) return -1;
    return (font->ascender() - font->descender() + font->line_gap()) * font_size / static_cast<float>(font->units_per_em());
}
}  // namespace

float align_share(TextAlign align, TextDirection direction, const TextBlock& block) noexcept {
    if (align == TextAlign::Right || (align == TextAlign::Left && block.right_to_left && direction != TextDirection::Ltr)) return 1.0f;
    return align == TextAlign::Center ? 0.5f : 0.0f;
}

float line_height_of(const TextStyle& style, const FontSet& fonts) {
    if (style.line_height > 0) return style.line_height;
    if (style.line_height < 0) {
        const std::size_t preferred = fonts.find_family(style.font_family);
        float spacing = face_spacing(fonts, preferred, style.font_size);
        if (spacing < 0) spacing = face_spacing(fonts, 0, style.font_size);
        if (spacing > 0) return spacing;
    }
    return style.font_size * 1.25f;
}

struct ShapedData {
    mutable text::RtlTextProcessor proc;  // visual_order reuses an internal scratch vector without mutating prepared state
    std::vector<std::uint8_t> collapsed;
    Shaped shaped;
    std::size_t paragraphs = 0;
    std::size_t preferred = npos;
    std::uint64_t revision = 0;
    bool right_to_left = false;
    bool face_pending = false;
};

bool ShapedText::face_pending() const noexcept { return data != nullptr && data->face_pending; }
std::size_t ShapedText::unit_count() const noexcept { return data != nullptr ? static_cast<std::size_t>(std::max(0, data->proc.unit_count())) : 0; }
float ShapedText::prefix_width(std::size_t units) const noexcept {
    if (data == nullptr) return 0.0f;
    const std::size_t limit = std::min(units, data->shaped.unit_advance.size());
    float w = 0.0f;
    for (std::size_t i = 0; i < limit; ++i) w += data->shaped.unit_advance[i];
    return w;
}

struct TextScratch::Impl {
    LayoutWork work;
    ShapedData data;
    TextBlock block;
};

struct TextScratchAccess {
    using Impl = TextScratch::Impl;
    static Impl& of(TextScratch& s) {
        if (s.impl_ == nullptr) s.impl_ = std::make_unique<TextScratch::Impl>();
        return *s.impl_;
    }
};

TextScratch::TextScratch() noexcept = default;
TextScratch::~TextScratch() = default;
TextScratch::TextScratch(TextScratch&&) noexcept = default;
TextScratch& TextScratch::operator=(TextScratch&&) noexcept = default;
void TextScratch::trim() noexcept { impl_.reset(); }
std::uint64_t TextScratch::plans_built() const noexcept { return impl_ != nullptr ? impl_->work.shape.plans_built() : 0; }

namespace {
template <class T> std::size_t held(const std::vector<T>& v) noexcept { return v.capacity() * sizeof(T); }
template <class T> void cap(std::vector<T>& v, std::size_t limit) {
    if (v.capacity() <= limit) return;
    std::vector<T> kept;
    kept.reserve(limit);
    v.swap(kept);
}
std::size_t held(const Shaped& s) noexcept { return held(s.glyphs) + held(s.clusters) + held(s.unit_cluster) + held(s.unit_advance) + held(s.cluster_start) + held(s.grapheme_start); }
std::size_t held(const TextBlock& b) noexcept { return held(b.glyphs) + held(b.lines) + held(b.pens); }
std::size_t held(const LayoutWork& w) noexcept {
    return held(w.cps) + held(w.unit_of) + held(w.breaks) + held(w.units) + held(w.order) + held(w.gb) + held(w.pair_gb) + held(w.levels) + held(w.emitted) + held(w.joining) +
           held(w.gclusters) + held(w.shaped) + held(w.prefix) + w.language.capacity() + w.lowered.capacity() + w.shape.bytes();
}
// After a paragraph over the cap every array of the scratch keeps room for the cap and no more.
void settle_cap(TextScratchAccess::Impl& s, std::size_t units) {
    if (units <= kTextScratchCap) return;
    const std::size_t limit = kTextScratchCap + 1;
    LayoutWork& w = s.work;
    cap(w.cps, limit); cap(w.unit_of, limit); cap(w.breaks, limit); cap(w.units, limit); cap(w.order, limit); cap(w.gb, limit); cap(w.pair_gb, limit);
    cap(w.levels, limit); cap(w.emitted, limit); cap(w.joining, limit); cap(w.gclusters, limit); cap(w.shaped, limit); cap(w.prefix, limit);
    w.shape.shrink_to(kTextScratchCap);
    s.data.proc.shrink_to(kTextScratchCap);
    cap(s.data.collapsed, limit);
    Shaped& sh = s.data.shaped;
    cap(sh.glyphs, limit); cap(sh.clusters, limit); cap(sh.unit_cluster, limit); cap(sh.unit_advance, limit); cap(sh.cluster_start, limit); cap(sh.grapheme_start, limit);
    cap(s.block.glyphs, limit); cap(s.block.lines, limit); cap(s.block.pens, limit);
}
}  // namespace

bool ShapedText::holds_over_cap() const noexcept {
    const std::size_t bound = 2 * (kTextScratchCap + 1);
    return data != nullptr && (data->shaped.unit_advance.capacity() > bound || data->shaped.glyphs.capacity() > bound || data->shaped.clusters.capacity() > bound);
}

std::size_t ShapedText::bytes() const noexcept { return data == nullptr ? 0 : sizeof(ShapedData) + data->proc.bytes() + data->collapsed.capacity() + held(data->shaped); }

std::size_t TextScratch::bytes() const noexcept {
    if (impl_ == nullptr) return 0;
    return sizeof(Impl) + held(impl_->work) + impl_->data.proc.bytes() + impl_->data.collapsed.capacity() + held(impl_->data.shaped) + held(impl_->block);
}

namespace {
void shape_into(ShapedData& sd, std::string_view utf8, const TextStyle& style, const FontSet& fonts, LayoutWork& w) {
    JAGE_PROFILE_ZONE("text.layout", "text");
    const InLayout in_layout;
    const std::uint64_t misses = fonts.face_misses();
    ShapedData* out = &sd;
    out->paragraphs = 0;
    out->face_pending = false;
    out->preferred = fonts.find_family(style.font_family);
    out->revision = fonts.revision();
    out->proc.options.rich_text = style.rich_text;
    out->proc.options.font_forms = true;
    out->proc.options.direction = style.direction == TextDirection::Ltr ? text::TextDirection::LeftToRight : style.direction == TextDirection::Rtl ? text::TextDirection::RightToLeft : text::TextDirection::Auto;
    out->proc.options.line_break.strictness = style.line_break == LineBreakMode::Loose ? text::LineBreakStrictness::Loose : style.line_break == LineBreakMode::Normal ? text::LineBreakStrictness::Normal : text::LineBreakStrictness::Strict;
    out->proc.options.line_break.anywhere = style.line_break == LineBreakMode::Anywhere;
    {
        std::string& l = w.lowered;
        l.assign(style.language);
        for (char& c : l) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        out->proc.options.line_break.east_asian = l.compare(0, 2, "ja") == 0 || l.compare(0, 2, "zh") == 0 || l.compare(0, 2, "ko") == 0;
    }
    out->proc.prepare(utf8);
    // the paragraph direction, not the presence of RTL runs; an empty text takes the style's
    const bool style_rtl = style.direction == TextDirection::Rtl;
    out->right_to_left = out->proc.unit_count() > 0 ? (out->proc.unit_paragraph_level(0) & 1) != 0 : style_rtl;
    const int n = out->proc.unit_count();
    // white-space normal and nowrap: a run of spaces and tabs takes the room of its first (CSS Text 3, 4.1.1), line feeds stay
    out->collapsed.clear();
    if (style.collapse_spaces) {
        out->collapsed.assign(static_cast<std::size_t>(n), 0);
        bool after_space = false;
        for (int u = 0; u < n; ++u) {
            if (out->proc.unit_deleted(u)) continue;
            const char32_t c = out->proc.unit_code_point(u);
            const bool space = c == ' ' || c == '\t';
            if (space && after_space) out->collapsed[static_cast<std::size_t>(u)] = 1;
            after_space = space;
        }
    }
    out->shaped.unit_cluster.assign(static_cast<std::size_t>(n) + 1, -1);
    out->shaped.unit_advance.assign(static_cast<std::size_t>(n) + 1, 0.0f);
    out->shaped.cluster_start.assign(static_cast<std::size_t>(n) + 1, 0);
    out->shaped.grapheme_start.assign(static_cast<std::size_t>(n) + 1, 0);
    out->shaped.glyphs.clear();
    out->shaped.clusters.clear();
    out->shaped.glyphs.reserve(static_cast<std::size_t>(n));
    out->shaped.clusters.reserve(static_cast<std::size_t>(n));
    if (n > 0) fonts.record_text_shaped();
    for (int ps = 0, u = 0; u <= n; ++u) {
        if (u < n && out->proc.unit_code_point(u) != '\n') continue;
        shape_paragraph(fonts, out->preferred, out->proc, ps, u, style, out->collapsed, out->shaped, w);
        ++out->paragraphs;
        ps = u + 1;
    }
    out->face_pending = fonts.face_misses() != misses;
}

// Empties a block for a new layout, keeping the capacity of its vectors.
void reset_block(TextBlock& block) {
    std::vector<GlyphQuad> glyphs = std::move(block.glyphs);
    std::vector<TextLine> lines = std::move(block.lines);
    std::vector<UnitPen> pens = std::move(block.pens);
    block = TextBlock{};
    glyphs.clear();
    lines.clear();
    pens.clear();
    block.glyphs = std::move(glyphs);
    block.lines = std::move(lines);
    block.pens = std::move(pens);
}

void layout_into(const ShapedData* shaped_data, const TextStyle& style, const FontSet& fonts, LayoutWork& w, TextBlock& block) {
    JAGE_PROFILE_ZONE("text.layout", "text");
    const InLayout in_layout;
    const std::uint64_t misses = fonts.face_misses();
    reset_block(block);
    block.font_size = style.font_size;
    if (shaped_data == nullptr) return;
    const ShapedData& sd = *shaped_data;
    text::RtlTextProcessor& proc = sd.proc;
    const Shaped& shaped = sd.shaped;
    const std::size_t preferred = sd.preferred;
    const float line_height = line_height_of(style, fonts);
    const bool style_rtl = style.direction == TextDirection::Rtl;
    block.right_to_left = sd.right_to_left;
    const int n = proc.unit_count();
    // the ascender of the preferred face sets the baseline of a line
    float ascent = style.font_size * 0.8f;
    auto face_ascent = [&](std::size_t i) {
        const FontFace& f = fonts.face(i);
        if (f.atlas.pixel_size <= 0) return -1.0f;
        if (f.atlas.ascender != 0 || f.atlas.glyphs.size() > 0) return f.atlas.ascender * scale_of(f, style.font_size);
        const assets::Font* font = f.font();
        return font != nullptr ? font->ascender() * (f.atlas.pixel_size / static_cast<float>(font->units_per_em())) * scale_of(f, style.font_size) : -1.0f;
    };
    if (preferred < fonts.count() && face_ascent(preferred) >= 0) ascent = face_ascent(preferred);
    else if (fonts.count() > 0 && face_ascent(0) >= 0) ascent = face_ascent(0);
    // the em box centred in the line; with the face's spacing or without a named face its ascender to descender box (half the leading above it)
    float content = style.font_size * 1.0f;
    if (style.line_height < 0 || preferred >= fonts.count()) { const std::size_t mf = preferred < fonts.count() ? preferred : 0; const float spacing = face_spacing(fonts, mf, style.font_size); if (spacing > 0) { const FontFace& f = fonts.face(mf); const assets::Font* font = f.font(); const float gap = f.atlas.pixel_size > 0 && f.atlas.line_gap != 0 ? f.atlas.line_gap * scale_of(f, style.font_size) : font != nullptr && font->units_per_em() != 0 ? font->line_gap() * style.font_size / static_cast<float>(font->units_per_em()) : 0; content = spacing - gap; } }
    const float baseline_offset = (line_height - content) / 2 + ascent;
    if (sd.face_pending || fonts.face_misses() != misses) {
        // a face it needs is being read: one line of the style's height and no width until it is
        reset_block(block);
        TextBlock& pending = block;
        pending.face_pending = true;
        pending.font_size = style.font_size;
        pending.right_to_left = sd.right_to_left;
        pending.height = style.line_height < 0 ? (style.pixel_grid > 0 ? std::ceil(line_height * style.pixel_grid - 0.001f) / style.pixel_grid : std::ceil(line_height - 0.001f)) : line_height;
        pending.baseline = baseline_offset;
        pending.lines.push_back(TextLine{0, 0, 0, line_height, baseline_offset, 0, 0, 0, n, sd.right_to_left});
        return;
    }
    block.pens.assign(static_cast<std::size_t>(n), UnitPen{});
    // line breaks: the paragraph breaks plus the wrap points (unit indexes)
    std::vector<int>& breaks = w.breaks;
    breaks.clear();
    if (style.max_width > 0 && style.white_space != WhiteSpace::NoWrap) {
        JAGE_PROFILE_ZONE("text.wrap", "text");
        breaks.reserve(static_cast<std::size_t>(n));
        for (int ps = 0, u = 0; u <= n; ++u) {
            if (u < n && proc.unit_code_point(u) != '\n') continue;
            wrap_paragraph(proc, shaped, ps, u, style.max_width, style.overflow_wrap == OverflowWrap::Anywhere || style.line_break == LineBreakMode::Anywhere, breaks, w.prefix);
            ps = u + 1;
        }
    }
    std::sort(breaks.begin(), breaks.end());
    std::vector<int>& units = w.units;
    std::vector<int>& order = w.order;
    std::vector<std::uint8_t>& levels = w.levels;
    std::vector<std::uint8_t>& emitted = w.emitted;
    emitted.assign(shaped.clusters.size(), 0);
    block.glyphs.reserve(shaped.glyphs.size());
    block.lines.reserve(breaks.size() + sd.paragraphs);
    float y = 0, max_w = 0;
    int line_start = 0;
    std::size_t break_index = 0;
    auto emit = [&](int start, int end, bool wrapped) {
        proc.visual_order(start, end, wrapped, units, levels, order);
        TextLine line{0, y, 0, line_height, y + baseline_offset, block.glyphs.size(), 0, start, end, start < n ? (proc.unit_paragraph_level(start) & 1) != 0 : style_rtl, wrapped};
        float x = 0;
        for (std::size_t k = 0; k < order.size(); ++k) {
            const int unit = units[static_cast<std::size_t>(order[k])];
            const char32_t cp = proc.unit_code_point(unit);
            if (text::is_directional_formatting(cp) || cp == '\n' || cp == '\r') continue;
            const int ci = shaped.unit_cluster[static_cast<std::size_t>(unit)];
            if (ci < 0) {
                const float from_x = x;
                x += shaped.unit_advance[static_cast<std::size_t>(unit)];
                block.pens[static_cast<std::size_t>(unit)] = UnitPen{from_x, x, (levels[static_cast<std::size_t>(order[k])] & 1) != 0, true, true};
                continue;
            }
            if (emitted[static_cast<std::size_t>(ci)] != 0) continue;
            emitted[static_cast<std::size_t>(ci)] = 1;
            const ClusterInfo& cluster = shaped.clusters[static_cast<std::size_t>(ci)];
            const bool odd = (levels[static_cast<std::size_t>(order[k])] & 1) != 0;
            float pen = x;
            for (std::size_t gi = 0; gi < cluster.count; ++gi) {
                const ParagraphGlyph& g = shaped.glyphs[cluster.first_glyph + (odd ? cluster.count - 1 - gi : gi)];
                if (g.ref.pending) {
                    // on its way: its pen and glyph id, filled once it is placed (fill_pending)
                    GlyphQuad q{};
                    q.x = pen + g.x_off;
                    q.y = line.baseline - g.y_off;
                    q.face = static_cast<std::uint32_t>(g.face);
                    q.code_point = g.cp;
                    q.unit = g.unit;
                    q.pen_x = pen + g.x_off;
                    q.base_y = line.baseline - g.y_off;
                    q.glyph = g.ref.id;
                    q.instance = g.ref.instance;
                    q.pending = true;
                    q.embolden = g.embolden;
                    ++block.pending_glyphs;
                    block.glyphs.push_back(q);
                } else if (g.ref.glyph != nullptr && g.ref.glyph->width > 0) {
                    const assets::AtlasGlyph& a = *g.ref.glyph;
                    const float sc = g.ref.pixel_size > 0 ? style.font_size / g.ref.pixel_size : 1.0f;
                    GlyphQuad q;
                    q.x = pen + g.x_off + a.bearing_x * sc;
                    q.y = line.baseline - g.y_off - a.bearing_y * sc;
                    q.w = static_cast<float>(a.width) * sc;
                    q.h = static_cast<float>(a.height) * sc;
                    q.u0 = static_cast<float>(a.x) / static_cast<float>(g.ref.texture_width);
                    q.v0 = static_cast<float>(a.y) / static_cast<float>(g.ref.texture_height);
                    q.u1 = static_cast<float>(a.x + a.width) / static_cast<float>(g.ref.texture_width);
                    q.v1 = static_cast<float>(a.y + a.height) / static_cast<float>(g.ref.texture_height);
                    q.face = static_cast<std::uint32_t>(g.face);
                    q.code_point = g.cp;
                    q.unit = g.unit;
                    q.texture_key = g.ref.texture_key;
                    q.color = g.ref.color;
                    q.pen_x = pen + g.x_off;
                    q.base_y = line.baseline - g.y_off;
                    q.glyph = a.glyph;
                    q.instance = g.ref.instance;
                    q.embolden = g.embolden;
                    block.seq = std::max(block.seq, g.ref.seq);
                    block.glyphs.push_back(q);
                }
                pen += g.advance;
            }
            const float x0 = x;
            x += cluster.width;
            // a ligature's width divided equally among its grapheme clusters (manual 13, "Caret")
            int from = unit, past = unit + 1;
            while (from > 0 && shaped.unit_cluster[static_cast<std::size_t>(from - 1)] == ci) --from;
            while (past < n && shaped.unit_cluster[static_cast<std::size_t>(past)] == ci) ++past;
            int parts = 0;
            for (int u = from; u < past; ++u) parts += u == from || shaped.grapheme_start[static_cast<std::size_t>(u)] != 0 ? 1 : 0;
            const float part = cluster.width / static_cast<float>(parts);
            int index = -1;
            for (int u = from; u < past; ++u) {
                const bool starts = u == from || shaped.grapheme_start[static_cast<std::size_t>(u)] != 0;
                if (starts) ++index;
                const float near_edge = index == 0 ? (odd ? x : x0) : odd ? x - part * static_cast<float>(index) : x0 + part * static_cast<float>(index);
                const float far_edge = index == parts - 1 ? (odd ? x0 : x) : odd ? x - part * static_cast<float>(index + 1) : x0 + part * static_cast<float>(index + 1);
                block.pens[static_cast<std::size_t>(u)] = odd ? UnitPen{far_edge, near_edge, true, true, starts} : UnitPen{near_edge, far_edge, false, true, starts};
            }
        }
        line.width = x;
        line.glyph_count = block.glyphs.size() - line.first_glyph;
        block.lines.push_back(line);
        max_w = std::max(max_w, x);
        y += line_height;
    };
    for (int u = 0; u <= n; ++u) {
        const bool at_end = u == n;
        const bool is_break = !at_end && (proc.unit_code_point(u) == '\n');
        const bool wraps = !at_end && !is_break && break_index < breaks.size() && breaks[break_index] == u && u > line_start;
        if (wraps) { emit(line_start, u, true); line_start = u; ++break_index; }
        while (break_index < breaks.size() && breaks[break_index] <= u) ++break_index;
        if (is_break || at_end) { emit(line_start, u, false); line_start = u + 1; }
    }
    // alignment: a right-to-left paragraph aligns right by default
    const float box_w = style.max_width > 0 ? style.max_width : max_w;
    const float share = align_share(style.align, style.direction, block);
    for (TextLine& line : block.lines) {
        const float shift = (box_w - line.width) * share;
        if (shift != 0) { line.x = shift; for (std::size_t i = line.first_glyph; i < line.first_glyph + line.glyph_count; ++i) { block.glyphs[i].x += shift; block.glyphs[i].pen_x += shift; } for (int u = line.first_unit; u < line.end_unit && u < n; ++u) { block.pens[static_cast<std::size_t>(u)].left += shift; block.pens[static_cast<std::size_t>(u)].right += shift; } }
    }
    block.width = style.max_width > 0 ? std::min(box_w, std::max(max_w, 0.0f)) : max_w;
    if (style.max_width > 0) block.width = max_w;
    // the face's spacing per line, the block rounded up to a pixel: of the panel's grid when it has one
    block.height = style.line_height < 0 ? (style.pixel_grid > 0 ? std::ceil(y * style.pixel_grid - 0.001f) / style.pixel_grid : std::ceil(y - 0.001f)) : y;
    block.baseline = block.lines.empty() ? baseline_offset : block.lines.front().baseline;
    if (block.pending_glyphs != 0 && fonts.revision() != sd.revision) (void)fill_pending(block, fonts);
}
}  // namespace

ShapedText shape_text(std::string_view utf8, const TextStyle& style, const FontSet& fonts) {
    TextScratch scratch;
    ShapedText out;
    shape_text(utf8, style, fonts, scratch, out);
    return out;
}

void shape_text(std::string_view utf8, const TextStyle& style, const FontSet& fonts, TextScratch& scratch, ShapedText& out) {
    TextScratchAccess::Impl& s = TextScratchAccess::of(scratch);
    // the caller's runs are refilled when no other ShapedText shares them; they were made mutable by make_shared below
    ShapedData* data = out.data != nullptr && out.data.use_count() == 1 ? const_cast<ShapedData*>(out.data.get()) : nullptr;
    if (data == nullptr) {
        auto fresh = std::make_shared<ShapedData>();
        data = fresh.get();
        out.data = std::move(fresh);
    }
    shape_into(*data, utf8, style, fonts, s.work);
    settle_cap(s, static_cast<std::size_t>(std::max(0, data->proc.unit_count())));
}

TextBlock layout_shaped_text(const ShapedText& shaped_text, const TextStyle& style, const FontSet& fonts) {
    TextScratch scratch;
    TextBlock block;
    layout_shaped_text(shaped_text, style, fonts, scratch, block);
    return block;
}

void layout_shaped_text(const ShapedText& shaped_text, const TextStyle& style, const FontSet& fonts, TextScratch& scratch, TextBlock& out) {
    TextScratchAccess::Impl& s = TextScratchAccess::of(scratch);
    layout_into(shaped_text.data.get(), style, fonts, s.work, out);
    settle_cap(s, shaped_text.unit_count());
}

TextBlock layout_text(std::string_view utf8, const TextStyle& style, const FontSet& fonts) {
    TextScratch scratch;
    TextBlock block;
    layout_text(utf8, style, fonts, scratch, block);
    return block;
}

void layout_text(std::string_view utf8, const TextStyle& style, const FontSet& fonts, TextScratch& scratch, TextBlock& out) {
    TextScratchAccess::Impl& s = TextScratchAccess::of(scratch);
    shape_into(s.data, utf8, style, fonts, s.work);
    layout_into(&s.data, style, fonts, s.work, out);
    settle_cap(s, static_cast<std::size_t>(std::max(0, s.data.proc.unit_count())));
}

void measure_text(std::string_view text, const TextStyle& style, const FontSet& fonts, float& width, float& height, float& baseline, bool* face_pending) {
    TextScratch scratch;
    measure_text(text, style, fonts, scratch, width, height, baseline, face_pending);
}

void measure_text(std::string_view text, const TextStyle& style, const FontSet& fonts, TextScratch& scratch, float& width, float& height, float& baseline, bool* face_pending) {
    TextScratchAccess::Impl& s = TextScratchAccess::of(scratch);
    layout_text(text, style, fonts, scratch, s.block);
    width = s.block.width;
    height = s.block.height;
    baseline = s.block.baseline;
    if (face_pending != nullptr) *face_pending = s.block.face_pending;
}

bool load_font_face(FontSet& set, std::string_view family, std::span<const std::uint8_t> font_bytes, std::span<const std::string_view> scripts, float pixel_size, std::string& error) {
    (void)scripts;
    auto font = std::make_shared<assets::Font>();
    if (!font->load(font_bytes, error)) return false;
    (void)set.add_font(family, std::move(font), pixel_size);
    return true;
}

std::string engine_font_directory() {
    std::string env;
    if (platform::get_env("JAGE_FONT_LIBRARY", env)) return env;
    // the build tree and the installed layout: <exe>/../share/jage/fonts, and the same for the test binaries two and three levels deeper
    const std::string exe = platform::executable_directory();
    for (const char* rel : {"../share/jage/fonts", "../../share/jage/fonts", "../../../share/jage/fonts", "../../../../share/jage/fonts"}) {
        const std::string n = platform::normalize(platform::join(exe, rel));
        if (platform::is_directory(n)) return n;
    }
    return platform::normalize(platform::join(exe, "../share/jage/fonts"));
}

namespace {
constexpr std::string_view kScLanguages[] = {"zh", "zh-hans", "zh-cn", "zh-sg"}, kScScripts[] = {"Hani", "Hira", "Kana", "Bopo", "Zyyy", "Zinh"};
constexpr std::string_view kJpLanguages[] = {"ja"}, kJpScripts[] = {"Hani", "Hira", "Kana", "Zyyy", "Zinh"};
constexpr std::string_view kTcLanguages[] = {"zh-hant", "zh-tw", "zh-hk", "zh-mo"}, kTcScripts[] = {"Hani", "Bopo", "Zyyy", "Zinh"};
constexpr std::string_view kKrLanguages[] = {"ko"}, kKrScripts[] = {"Hang", "Hani", "Zyyy", "Zinh"};
constexpr std::string_view kThLanguages[] = {"th"}, kThScripts[] = {"Thai", "Zyyy", "Zinh"};
constexpr std::string_view kEmojiScripts[] = {"Zyyy", "Zinh"};
constexpr std::string_view kLgcScripts[] = {"Latn", "Grek", "Cyrl", "Zyyy", "Zinh"};
constexpr std::string_view kArLanguages[] = {"ar", "fa", "ckb", "ku-arab", "ur", "ps", "sd", "ug"}, kArScripts[] = {"Arab", "Zyyy", "Zinh"};
constexpr std::string_view kHeLanguages[] = {"he", "iw", "yi"}, kHeScripts[] = {"Hebr", "Zyyy", "Zinh"};
constexpr std::string_view kCjkPart = "fonts-cjk";
constexpr DefaultFace kDefaultFaces[] = {
    {"NotoSansSC", "NotoSansSC-Regular.otf", kScLanguages, kScScripts, false, {}, "OFL-NotoSansCJK.txt", true, {}},
    {"NotoSansJP", "NotoSansJP-Regular.otf", kJpLanguages, kJpScripts, false, {}, {}, false, kCjkPart},
    {"NotoSansTC", "NotoSansTC-Regular.otf", kTcLanguages, kTcScripts, false, {}, {}, false, kCjkPart},
    {"NotoSansKR", "NotoSansKR-Regular.otf", kKrLanguages, kKrScripts, false, {}, {}, false, kCjkPart},
    {"NotoSansThai", "NotoSansThai-Regular.ttf", kThLanguages, kThScripts, false, {}, "OFL-NotoSansThai.txt", false, {}},
    {"NotoColorEmoji", "Noto-COLRv1.ttf", {}, kEmojiScripts, true, {}, "OFL-NotoEmoji.txt", false, {}},
    {"NotoSans", "NotoSans-Regular.ttf", {}, kLgcScripts, false, "NotoSans-Bold.ttf", "OFL-NotoSans.txt", true, {}},
    {"NotoSansArabic", "NotoSansArabic-Regular.ttf", kArLanguages, kArScripts, false, "NotoSansArabic-Bold.ttf", "OFL-NotoSansArabic.txt", false, {}},
    {"NotoSansHebrew", "NotoSansHebrew-Regular.ttf", kHeLanguages, kHeScripts, false, "NotoSansHebrew-Bold.ttf", "OFL-NotoSansHebrew.txt", false, {}},
};
}  // namespace

std::span<const DefaultFace> default_faces() noexcept { return kDefaultFaces; }

const DefaultFace* default_face_of_file(std::string_view file) noexcept {
    for (const DefaultFace& f : kDefaultFaces) if (f.file == file || (!f.bold_file.empty() && f.bold_file == file)) return &f;
    return nullptr;
}

const DefaultFace* default_face_of_language(std::string_view language) noexcept {
    const DefaultFace* best = nullptr;
    std::size_t best_len = 0;
    for (const DefaultFace& f : kDefaultFaces)
        for (const std::string_view tag : f.languages)
            if (language_prefix(language, tag) && tag.size() > best_len) { best = &f; best_len = tag.size(); }
    return best;
}

bool load_default_fonts(FontSet& set, std::string& error, std::string_view directory, std::vector<std::string>* missing, float pixel_size) {
    const std::string dir = directory.empty() ? engine_font_directory() : std::string(directory);
    if (!platform::is_directory(dir)) { error = "the default fonts are not in " + dir; return false; }
    bool any = false;
    std::string asked;  // a part this engine lacks: its faces stand in the order, and the first character of their own scripts asks for the part
    for (const DefaultFace& e : kDefaultFaces) {
        const std::string path = platform::join(dir, e.file);
        const bool there = platform::exists(path);
        if (!there && directory.empty() && !e.part.empty() && asked != e.part && core::lacks_engine_part(e.part)) asked = e.part;
        if (!there && (e.part.empty() || asked != e.part)) {  // a built game ships the faces its languages need
            if (missing != nullptr) missing->emplace_back(e.file);
            continue;
        }
        const std::size_t index = set.add_file(e.family, path, pixel_size, e.languages);
        for (const std::string_view s : e.scripts)
            if (there || (s != "Zyyy" && s != "Zinh")) set.face(index).scripts.emplace_back(s);
        set.face(index).color_hint = e.emoji;
        any = true;
        if (e.bold_file.empty()) continue;
        const std::string bold = platform::join(dir, e.bold_file);
        if (!platform::exists(bold)) {
            if (missing != nullptr) missing->emplace_back(e.bold_file);
            continue;
        }
        const std::size_t twin = set.add_file(e.family, bold, pixel_size);
        for (const std::string_view s : e.scripts) set.face(twin).scripts.emplace_back(s);
        set.set_bold_face(index, twin);
    }
    if (!any) error = "no default font in " + dir;
    return any;
}

void add_noto_sc_latin_scripts(FontSet& set) {
    for (std::size_t i = 0; i < set.count(); ++i) {
        FontFace& f = set.face(i);
        if (f.family != "NotoSansSC") continue;
        for (const char* script : {"Latn", "Grek", "Cyrl"})
            if (std::find(f.scripts.begin(), f.scripts.end(), script) == f.scripts.end()) f.scripts.emplace_back(script);
    }
}

float project_sdf_size(const core::json::Value& settings, std::vector<std::string>& issues) {
    const auto* world = settings.find("world");
    const auto* size = world ? world->find("sdf_pixel_size") : nullptr;
    if (!size) return 0;
    if (size->is_number()) {
        const double n = size->as_double();
        if (n == 32 || n == 48 || n == 64) return static_cast<float>(n);
    }
    issues.emplace_back("ui.world.sdf_pixel_size takes 32, 48 or 64 pixels per em");
    return 0;
}

SystemFontOptions system_font_options_from_json(const core::json::Value& ui_settings, SystemFontOptions base, std::vector<std::string>& issues) {
    const core::json::Value* v = ui_settings.find("system_font_weights");
    if (v == nullptr) return base;
    if (v->type() != core::json::Type::Bool) issues.push_back("ui.system_font_weights is true or false");
    else base.real_weights = v->as_bool();
    return base;
}

SystemFontOptions project_system_font_options(std::string_view root) {
    std::string text;
    core::json::Value project;
    core::json::ParseError error;
    if (!platform::read_text(platform::join(std::string(root), "project.json"), text) || !core::json::parse(text, project, error)) return {};
    const core::json::Value* settings = project.type() == core::json::Type::Object ? project.find("settings") : nullptr;
    const core::json::Value* ui_settings = settings != nullptr && settings->type() == core::json::Type::Object ? settings->find("ui") : nullptr;
    if (ui_settings == nullptr || ui_settings->type() != core::json::Type::Object) return {};
    std::vector<std::string> issues;
    const SystemFontOptions out = system_font_options_from_json(*ui_settings, {}, issues);
    for (const std::string& i : issues) core::emit(core::Severity::Warning, "ui", i);
    return out;
}

bool add_system_font(FontSet& set) { return set.find_family(kSystemFamily) != npos || add_system_font(set, SystemFontOptions{}); }

bool add_system_font(FontSet& set, const SystemFontOptions& options) {
    platform::SystemFont system;
    if (const std::size_t there = set.find_family(kSystemFamily); there != npos) {
        set.face(there).variable_weight = options.real_weights;
        return true;
    }
    if (!platform::system_ui_font(system)) return false;
    const platform::EngineRootAccess regular_folder(platform::EngineRoot::System, platform::parent_path(system.regular), false);
    const platform::EngineRootAccess bold_folder(platform::EngineRoot::System, platform::parent_path(system.bold), false);
    if (!platform::exists(system.regular)) return false;
    const std::size_t index = set.add_file(kSystemFamily, system.regular, options.pixel_size);
    FontFace& regular = set.face(index);
    regular.fallback = false;
    regular.optical_size = system.optical_size;
    regular.apply_tracking = system.apply_tracking;
    regular.variable_weight = options.real_weights;
    if (system.regular_weight > 0.0f) regular.variation = {assets::VariationCoord{assets::kAxisWeight, system.regular_weight}};
    if (!system.bold.empty() && platform::exists(system.bold)) {
        const std::size_t twin = set.add_file(kSystemFamily, system.bold, options.pixel_size);
        set.face(twin).optical_size = system.optical_size;
        set.face(twin).apply_tracking = system.apply_tracking;
        set.set_bold_face(index, twin);
    }
    return true;
}

std::string missing_default_fonts_text(std::string_view directory, const std::vector<std::string>& missing) {
    std::string list;
    for (const std::string& m : missing) list += (list.empty() ? "" : ", ") + m;
    return "the font library " + (directory.empty() ? engine_font_directory() : std::string(directory)) + " lacks " + list;
}

}  // namespace jage::ui
