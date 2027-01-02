#include "jage/ui/painter.hpp"

#include "check_mark.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/ui/credits.hpp"

#include <algorithm>
#include <cmath>
#include <unordered_set>
#include <utility>
#include <vector>

namespace jage::ui {
namespace {
// the vector paths of every paint in the profiler's frame: the counters' last sample of a frame is its total
void count_vector_paths(const VectorStats& stats) {
    struct Frame { std::uint64_t frame = ~std::uint64_t{0}; std::uint64_t paths = 0, vertices = 0; };
    static thread_local Frame total;
    const std::uint64_t now = core::current_frame();
    if (total.frame != now) total = Frame{now, 0, 0};
    total.paths += stats.paths;
    total.vertices += stats.vertices;
    core::counter("ui.vector_paths", "ui", static_cast<std::int64_t>(total.paths));
    core::counter("ui.vector_vertices", "ui", static_cast<std::int64_t>(total.vertices));
}
}  // namespace

namespace {
bool same_style(const TextStyle& a, const TextStyle& b) {
    return a.font_size == b.font_size && a.font_family == b.font_family && a.line_height == b.line_height && a.letter_spacing == b.letter_spacing && a.align == b.align && a.white_space == b.white_space && a.overflow_wrap == b.overflow_wrap && a.line_break == b.line_break && a.language == b.language && a.direction == b.direction && a.max_width == b.max_width && a.rich_text == b.rich_text && a.collapse_spaces == b.collapse_spaces && a.pixel_grid == b.pixel_grid && a.bold == b.bold && a.font_weight == b.font_weight;
}
bool same_shape_style(const TextStyle& a, const TextStyle& b) {
    return a.font_size == b.font_size && a.font_family == b.font_family && a.letter_spacing == b.letter_spacing && a.line_break == b.line_break && a.language == b.language && a.direction == b.direction && a.rich_text == b.rich_text && a.collapse_spaces == b.collapse_spaces && a.bold == b.bold && a.font_weight == b.font_weight;
}
bool same_ellipsis_style(const TextStyle& a, const TextStyle& b) {
    if (!same_shape_style(a, b) || a.line_height != b.line_height || a.pixel_grid != b.pixel_grid) return false;
    const bool a_shifted = a.max_width > 0 && (a.align != TextAlign::Left || a.direction == TextDirection::Rtl);
    const bool b_shifted = b.max_width > 0 && (b.align != TextAlign::Left || b.direction == TextDirection::Rtl);
    if (a_shifted || b_shifted) return a.max_width == b.max_width && a.align == b.align;
    return true;
}
// a mask glyph no face covers draws as '*', so a cluster never shows as nothing
void settle_mask(const Element& e, const FontSet& fonts) {
    if (!e.masked()) return;
    bool covered = false;
    for (std::size_t i = 0; i < fonts.count() && !covered; ++i) covered = fonts.face(i).covers(e.style().password_mask);
    e.set_mask_fallback(covered ? 0 : U'*');
}
bool has_text(const Element& e) { return !e.display_text().empty() && (e.type() == "Label" || e.type() == "Button" || e.text_field() || e.children().empty()); }
}  // namespace

std::vector<const Element*> profiled_texts(const Element& root) {
    std::vector<const Element*> out;
    root.visit([&](const Element& e) { if (!e.display_text().empty() && (e.password() || !e.password_protected())) out.push_back(&e); });
    return out;
}

TextStyle Painter::text_style_of(const Element& e, float max_width) const {
    TextStyle t;
    text_style_of(e, max_width, t);
    return t;
}

void Painter::text_style_of(const Element& e, float max_width, TextStyle& t) const {
    const ComputedStyle& s = e.style();
    std::string family = std::move(t.font_family), language = std::move(t.language);
    t = TextStyle{};
    t.font_family = std::move(family);
    t.language = std::move(language);
    t.font_size = s.font_size;
    t.font_family = s.font_family;
    t.line_height = s.line_height;
    t.letter_spacing = s.letter_spacing;
    t.align = s.text_align;
    t.white_space = s.white_space;
    t.overflow_wrap = s.overflow_wrap;
    t.line_break = s.line_break;
    t.language = s.language;
    t.direction = s.direction;
    t.bold = s.font_weight >= 600;
    t.font_weight = s.font_weight;
    if (e.wraps_text()) t.overflow_wrap = OverflowWrap::Anywhere;
    else if (e.multiline()) t.white_space = WhiteSpace::NoWrap;
    t.max_width = t.white_space == WhiteSpace::NoWrap ? 0 : max_width;
    t.collapse_spaces = s.white_space != WhiteSpace::Pre && !e.text_field();
    t.pixel_grid = e.wraps_text() && e.document() ? e.document()->pixel_grid() : pixel_grid_;
}

// A face read or added since the last look: every size, shaped run and block is laid out again.
void Painter::check_faces() const {
    if (fonts_->face_revision() == face_revision_ && fonts_->count() == measured_faces_) return;
    face_revision_ = fonts_->face_revision();
    measured_faces_ = fonts_->count();
    measure_cache_.clear();
    shaped_cache_.clear();
    ellipsis_cache_.clear();
    blocks_stale_ = true;
}

void Painter::forget_removed(const Element& e) const {
    if (last_size_.size() < forget_at_ && measure_cache_.size() < forget_at_ && shaped_cache_.size() < forget_at_) return;
    std::unordered_set<std::uint64_t> live;
    const Element* root = &e;
    while (root->parent() != nullptr) root = root->parent();
    root->visit([&](const Element& in) { live.insert(in.id()); });
    const auto removed = [&](const auto& kv) { return !live.contains(kv.first); };
    std::erase_if(measure_cache_, removed);
    std::erase_if(shaped_cache_, removed);
    std::erase_if(last_size_, removed);
    forget_at_ = 256 + 2 * std::max({last_size_.size(), measure_cache_.size(), shaped_cache_.size()});
}

namespace {
std::size_t block_bytes(const TextBlock& b) noexcept { return b.glyphs.capacity() * sizeof(GlyphQuad) + b.lines.capacity() * sizeof(TextLine) + b.pens.capacity() * sizeof(UnitPen); }
// The one rule of the painter's text memory: a holder whose capacity exceeds twice the cap is released when its use ends,
// and a block handed to an element in that state is first cut to its text's size (manual 13, "Text scratch").
constexpr std::size_t kBlockBound = 2 * (kTextScratchCap + 1), kTextBound = 2 * (4 * kTextScratchCap + 1);
enum class Settle : std::uint8_t { Release, Keep };
bool over_cap(const TextBlock& b) noexcept { return b.pens.capacity() > kBlockBound || b.glyphs.capacity() > kBlockBound || b.lines.capacity() > kBlockBound; }
void settle(TextBlock& b, Settle how = Settle::Release) {
    if (!over_cap(b)) return;
    if (how == Settle::Keep) { TextBlock fitted = b; b = std::move(fitted); }
    else b = TextBlock{};
}
void settle(ShapedText& s) { if (s.holds_over_cap()) s.data.reset(); }
void settle(std::string& s) { if (s.capacity() > kTextBound) std::string().swap(s); }
void settle(std::vector<std::size_t>& v) { if (v.capacity() > kTextBound) std::vector<std::size_t>().swap(v); }
}  // namespace

std::size_t Painter::working_bytes() const noexcept {
    return spare_shaped_.bytes() + tooltip_shaped_.bytes() + block_bytes(measure_block_) + block_bytes(ellipsis_block_) + block_bytes(probe_block_) + block_bytes(best_block_) +
           probe_text_.capacity() + cuts_.capacity() * sizeof(std::size_t);
}

std::size_t Painter::kept_text_bytes(const Element& e) const noexcept {
    std::size_t n = 0;
    if (const auto it = text_cache_.find(e.id()); it != text_cache_.end()) n += block_bytes(it->second.latest) + block_bytes(it->second.block) + it->second.text.capacity();
    if (const auto it = measure_cache_.find(e.id()); it != measure_cache_.end()) for (const MeasureEntry& k : it->second) n += block_bytes(k.block) + k.text.capacity();
    if (const auto it = shaped_cache_.find(e.id()); it != shaped_cache_.end()) n += it->second.shaped.bytes() + it->second.text.capacity();
    return n;
}

std::size_t Painter::kept_text_bytes() const noexcept {
    std::size_t n = working_bytes() + block_bytes(tooltip_block_) + tooltip_text_.capacity();
    for (const auto& [id, c] : text_cache_) n += block_bytes(c.latest) + block_bytes(c.block) + c.text.capacity();
    for (const auto& [id, known] : measure_cache_) for (const MeasureEntry& k : known) n += block_bytes(k.block) + k.text.capacity();
    for (const auto& [id, entry] : shaped_cache_) n += entry.shaped.bytes() + entry.text.capacity();
    return n;
}


void Painter::invalidate_text_blocks() {
    if (!blocks_stale_) return;
    for (auto& [id, entry] : text_cache_) entry.width = -2;
    tooltip_valid_ = false;
    blocks_stale_ = false;
}

ShapedText Painter::shaped_for(std::uint64_t id, const std::string& text, const TextStyle& style) const {
    if (const auto it = shaped_cache_.find(id); it != shaped_cache_.end() && it->second.text == text && same_shape_style(it->second.style, style)) {
        it->second.used = frame_;
        return it->second.shaped;
    }
    // shaped into the spare runs; kept, they trade places with the entry's, whose capacity the next text reuses
    if (spare_shaped_.data != nullptr && spare_shaped_.data.use_count() == 1) ++spare_refills_;
    shape_text(text, style, *fonts_, scratch(), spare_shaped_);
    ShapedText sh = spare_shaped_;
    if (sh.unit_count() > 0) ++pending_shapes_;
    if (!sh.face_pending()) {
        ShapedEntry& entry = shaped_cache_[id];
        settle(entry.text);
        entry.text.assign(text);
        entry.style = style;
        entry.used = frame_;
        std::swap(entry.shaped, spare_shaped_);
    }
    settle(spare_shaped_);
    return sh;
}

const TextBlock& Painter::ellipsis_for(const TextStyle& style) const JAGE_LIFETIMEBOUND {
    for (EllipsisEntry& e : ellipsis_cache_) {
        if (same_ellipsis_style(e.style, style)) {
            if (e.block.pending_glyphs != 0 && fonts_->revision() != e.revision) {
                e.revision = fonts_->revision();
                (void)fill_pending(e.block, *fonts_);
            }
            return e.block;
        }
    }
    layout_text("\xE2\x80\xA6", style, *fonts_, scratch(), ellipsis_block_);
    ++pending_shapes_;
    if (!ellipsis_block_.face_pending && ellipsis_block_.pending_glyphs == 0) {
        if (ellipsis_cache_.size() >= 16) ellipsis_cache_.erase(ellipsis_cache_.begin());
        ellipsis_cache_.push_back(EllipsisEntry{style, ellipsis_block_, fonts_->revision()});
    }
    return ellipsis_block_;
}

namespace {

// A sprite source's rect of its whole texture; false for any other source.
bool sprite_rect(ImageProvider& images, std::string_view source, const TextureRef& tex, SpriteImage& sp) {
    return source.starts_with(kSpriteSource) && tex.width > 0 && tex.height > 0 && images.sprite(source, sp) && sp.width > 0 && sp.height > 0;
}

// A sprite's rect into `r` as background-scale says: nine-sliced by the style's slices, else by the sprite's border; `box` cuts it to its radii.
void paint_sprite(DrawList& out, const Rect& r, const TextureRef& tex, const SpriteImage& sp, const ComputedStyle& s, const float radii[4] = nullptr, const Rect* box = nullptr) {
    const Rect sub{static_cast<float>(sp.x), static_cast<float>(sp.y), static_cast<float>(sp.width), static_cast<float>(sp.height)};
    const bool styled = s.background_slice_set;
    const float slice[4] = {styled ? s.background_slice[0] : sp.border[3], styled ? s.background_slice[1] : sp.border[2], styled ? s.background_slice[2] : sp.border[1], styled ? s.background_slice[3] : sp.border[0]};
    const float tw = static_cast<float>(tex.width), th = static_cast<float>(tex.height);
    Rect ir = r;
    if (s.background_scale == ScaleMode::ScaleToFit) {
        const float sc = std::min(r.width / sub.width, r.height / sub.height);
        ir.width = sub.width * sc; ir.height = sub.height * sc; ir.x = r.x + (r.width - ir.width) / 2; ir.y = r.y + (r.height - ir.height) / 2;
    }
    if (slice[0] + slice[1] + slice[2] + slice[3] > 0) out.image_sliced(ir, tex, s.tint, slice, s.background_slice_scale, sub, radii, box, s.background_slice_repeat[0], s.background_slice_repeat[1]);
    else if (s.background_scale == ScaleMode::ScaleAndCrop) {
        const float sc = std::max(r.width / sub.width, r.height / sub.height);
        const float vw = r.width / sc, vh = r.height / sc, cx = sub.x + sub.width / 2, cy = sub.y + sub.height / 2;
        out.image(r, tex, s.tint, (cx - vw / 2) / tw, (cy - vh / 2) / th, (cx + vw / 2) / tw, (cy + vh / 2) / th, radii, box);
    } else out.image(ir, tex, s.tint, sub.x / tw, sub.y / th, (sub.x + sub.width) / tw, (sub.y + sub.height) / th, radii, box);
}

}  // namespace

MeasureFunction Painter::measure() const {
    return [this](const MeasureRequest& r) {
        MeasureResult m;
        const Element& e = *r.element;
        if (e.type() == "Image") {
            TextureRef tex;
            SpriteImage& sp = sprite_;
            const std::string_view source = image_source(e);
            if (images_ && images_->resolve(source, tex, nullptr)) {
                const bool sprite = sprite_rect(*images_, source, tex, sp);
                m.width = static_cast<float>(sprite ? sp.width : tex.width);
                m.height = static_cast<float>(sprite ? sp.height : tex.height);
            }
            else { m.width = 32; m.height = 32; }
            return m;
        }
        if (e.type() == "InputGlyph") {
            if (const Document* doc = e.document()) return doc->measure_input_glyph(e, fonts_.get(), r.available_height, r.height_definite);
            return m;
        }
        settle_mask(e, *fonts_);
        TextStyle& st = measure_style_;
        text_style_of(e, r.width_definite ? r.available_width : 0, st);
        check_faces();
        forget_removed(e);
        const std::string& text = e.display_text();
        if (e.wraps_text() && !blocks_stale_) {
            const auto it = text_cache_.find(e.id());
            if (it != text_cache_.end() && it->second.width >= 0 && same_style(it->second.style, st) && it->second.text == text) {
                const TextBlock& b = it->second.latest;
                if (r.text_block) *r.text_block = &b;
                return MeasureResult{text.empty() ? 0.0f : std::max(b.width, 60.0f), b.height, b.baseline};
            }
        }
        std::vector<MeasureEntry>& known = measure_cache_[e.id()];
        for (MeasureEntry& k : known)
            if (!k.free && k.text == text && same_style(k.style, st)) {
                k.used = frame_;
                if (const auto sit = shaped_cache_.find(e.id()); sit != shaped_cache_.end()) sit->second.used = frame_;
                if (r.text_block) *r.text_block = &k.block;
                return k.result;
            }
        const ShapedText sh = shaped_for(e.id(), text, st);
        TextBlock& blk = measure_block_;
        layout_shaped_text(sh, st, *fonts_, scratch(), blk);
        m.width = blk.width;
        m.height = blk.height;
        m.baseline = blk.baseline;
        if (blk.face_pending) {
            settle(measure_block_);
            // not cached: measured again once the face is read; a changed text keeps its last size meanwhile
            if (const auto last = last_size_.find(e.id()); last != last_size_.end()) { last->second.used = frame_; return last->second.result; }
            if (e.text_field()) m.width = std::max(m.width, 60.0f);
            return m;
        }
        if (e.text_field()) m.width = std::max(m.width, 60.0f);
        // an empty text has no line (CSS 2.2, 9.4.2); an empty text field keeps one for its caret
        if (text.empty()) { m.height = !e.text_field() ? 0.0f : st.line_height < 0 ? (st.pixel_grid > 0 ? std::ceil(line_height_of(st, *fonts_) * st.pixel_grid - 0.001f) / st.pixel_grid : std::ceil(line_height_of(st, *fonts_) - 0.001f)) : line_height_of(st, *fonts_); m.width = 0; }
        // a free entry, else a new one up to eight, else the least recently asked: overwritten in place, its block swapped with the measured one
        MeasureEntry* slot = nullptr;
        for (MeasureEntry& k : known) if (k.free) { slot = &k; ++free_entries_taken_; break; }
        if (slot == nullptr && known.size() < 8) slot = &known.emplace_back();
        if (slot == nullptr) { slot = &known.front(); for (MeasureEntry& k : known) if (k.used < slot->used) slot = &k; }
        settle(slot->text);
        slot->text.assign(text);
        slot->style = st;
        slot->result = m;
        settle(blk, Settle::Keep);
        std::swap(slot->block, blk);
        slot->revision = fonts_->revision();
        slot->used = frame_;
        slot->free = false;
        if (r.text_block) *r.text_block = &slot->block;
        last_size_[e.id()] = LastSize{m, frame_};
        settle(measure_block_);
        return m;
    };
}

namespace {
// An element as diagnostics name it: its type and name, never its text (a password field's is secret)
std::string named(const Element& e) { return std::string(e.type()) + (e.name().empty() ? std::string() : " '" + e.name() + "'"); }

void report_pending(const std::string& what, std::uint32_t glyphs) {
    core::emit(core::Severity::Error, "ui", what + " was painted on a fixed clock with " + std::to_string(glyphs) +
               " glyph(s) a layout asked for before the paint and nothing settled: the run does not replay the same (settle the fonts before paint, manual 13, \"Glyph pages\")");
}
}  // namespace

Rect caret_rect(float pen_x, float y, float line_height, float pixels_per_point, bool right_to_left) noexcept {
    const float grid = pixels_per_point > 0 ? pixels_per_point : 1.0f;
    const float at = std::round(pen_x * grid), width = std::max(1.0f, std::round(grid));
    return Rect{(right_to_left ? at - width : at) / grid, y, width / grid, line_height};
}

Document::CaretLocator Painter::caret_locator() const {
    return [this](const Element& e, float x, std::size_t line) {
        if (e.text_field() && e.text().empty()) return 0;
        const auto it = text_cache_.find(e.id());
        return it != text_cache_.end() ? it->second.latest.unit_at(x - it->second.align_shift, line) : -1;
    };
}

bool Painter::text_became_ready() {
    if (face_revision_ != fonts_->face_revision()) return true;
    for (auto& [id, c] : text_cache_) {
        if (c.used != frame_ || !c.waiting || c.text.empty() || c.latest.face_pending) continue;
        if (c.revision != fonts_->revision()) {
            c.revision = fonts_->revision();
            (void)fill_pending(c.latest, *fonts_);
        }
        if (c.latest.complete(*fonts_)) return true;
    }
    return false;
}

void Painter::take_complete(CacheEntry& c, const Element& e) {
    if (!c.latest.complete(*fonts_) || !pixel_glyphs_ready(c.latest, *fonts_, c.style.font_size, e.style().text_outline, pixel_grid_)) return;
    settle(c.block);
    c.block = c.latest;
    c.has_block = true;
    c.waiting = false;
    c.grid = pixel_grid_;
}

bool Painter::CacheEntry::hidden_plate(const Document& doc) const noexcept {
    if (!placed_text || life.expired() || placed_text->document() != &doc) return false;
    for (const auto* p = placed_text; p; p = p->parent()) if (!p->placement_visible()) return true;
    return false;
}

const Painter::CacheEntry& Painter::block_for(const Element& e, float max_width) JAGE_LIFETIMEBOUND {
    settle_mask(e, *fonts_);
    TextStyle& st = block_style_;
    text_style_of(e, text_wrap_width(e), st);  // max_width is the box's: an ellipsis cuts there
    check_faces();
    invalidate_text_blocks();
    CacheEntry& c = text_cache_[e.id()];
    if (c.width == -1) {
        for (const Element* p = &e; p; p = p->parent()) {
            if (!p->placement()) continue;
            c.placed_text = &e;
            c.life = e.lifetime();
            break;
        }
    }
    c.used = frame_;
    const auto hint = e.text_field() && e.text().empty() ? e.attributes().find("placeholder") : e.attributes().end();
    const bool placeholder = hint != e.attributes().end() && !hint->second.empty();
    const std::string& text = placeholder ? hint->second : e.display_text();
    if (c.placeholder != placeholder) {
        c.placeholder = placeholder;
        c.has_block = false;  // never keep a hint under new input while its glyphs arrive, or vice versa
        c.waiting = true;
    }
    if (c.text != text || !same_style(c.style, st) || c.width != max_width) {
        if (e.wraps_text()) const_cast<Element&>(e).reveal_caret_ = true;
        settle(c.latest);
        settle(c.text);
        c.text.assign(text);
        c.style = st;
        c.width = max_width;
        c.revision = fonts_->revision();
        const std::uint64_t pp_before = fonts_->stats().pending_at_paint;
        bool reused_block = false;
        if (const auto mit = measure_cache_.find(e.id()); mit != measure_cache_.end()) {
            for (MeasureEntry& k : mit->second) {
                if (!k.free && k.text == text && same_style(k.style, st)) {
                    k.used = frame_;
                    c.latest = k.block;
                    if (c.latest.pending_glyphs != 0 && fonts_->revision() != k.revision) (void)fill_pending(c.latest, *fonts_);
                    reused_block = true;
                    break;
                }
            }
        }
        ShapedText sh;
        if (!reused_block) {
            sh = shaped_for(e.id(), text, st);
            layout_shaped_text(sh, st, *fonts_, scratch(), c.latest);
        } else if (const auto sit = shaped_cache_.find(e.id()); sit != shaped_cache_.end()) {
            sit->second.used = frame_;
            sh = sit->second.shaped;
        }
        c.waiting = true;
        c.reported = false;
        const ComputedStyle& s = e.style();
        // text-overflow: ellipsis on a line that overflows its hidden, unwrapped box: the longest prefix that fits with "..."
        if (!c.latest.face_pending && s.text_overflow == TextOverflow::Ellipsis && s.overflow != Overflow::Visible && s.white_space != WhiteSpace::Normal && c.latest.width > max_width + 0.5f) {
            std::vector<std::size_t>& cuts = cuts_;  // code point boundaries
            cuts.clear();
            cuts.reserve(text.size());
            for (std::size_t i = 1; i < text.size(); ++i) if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) cuts.push_back(i);
            const float limit = max_width + 0.5f;
            // the probes lay out into probe_block_; one that fits trades places with best_block_
            TextBlock& best = best_block_;
            best = ellipsis_for(st);
            const float ell_w = best.width;
            auto probe = [&](std::size_t count) -> TextBlock& {
                ++pending_shapes_;
                probe_text_.assign(text, 0, cuts[count - 1]);
                probe_text_ += "\xE2\x80\xA6";
                layout_text(probe_text_, st, *fonts_, scratch(), probe_block_);
                return probe_block_;
            };
            auto binary_range = [&](std::size_t lo, std::size_t hi) {
                while (lo < hi) {
                    const std::size_t mid = (lo + hi + 1) / 2;
                    TextBlock& b = probe(mid);
                    if (b.width <= limit) { std::swap(best, b); lo = mid; }
                    else hi = mid - 1;
                }
            };
            if (!sh.valid()) sh = shaped_for(e.id(), text, st);
            if (sh.valid() && sh.unit_count() == cuts.size() + 1) {
                // advance-guided search from the already-shaped full text, confirming the boundary so cuts match plain binary search
                std::size_t k = 0;
                while (k < cuts.size() && sh.prefix_width(k + 1) + ell_w <= limit) ++k;
                auto step_up = [&](std::size_t start) {
                    std::size_t cur = start;
                    int steps = 0;
                    while (cur < cuts.size()) {
                        if (++steps > 2) { binary_range(cur, cuts.size()); return; }
                        TextBlock& nxt = probe(cur + 1);
                        if (nxt.width <= limit) { std::swap(best, nxt); ++cur; }
                        else return;
                    }
                };
                if (k > 0) {
                    TextBlock& b = probe(k);
                    if (b.width <= limit) {
                        std::swap(best, b);
                        step_up(k);
                    } else {
                        int steps = 0;
                        while (k > 1) {
                            if (++steps > 2) { binary_range(0, k - 1); break; }
                            --k;
                            TextBlock& prev = probe(k);
                            if (prev.width <= limit) { std::swap(best, prev); break; }
                        }
                    }
                } else if (!cuts.empty()) {
                    step_up(0);
                }
            } else {
                binary_range(0, cuts.size());
            }
            settle(best, Settle::Keep);
            std::swap(c.latest, best);
            settle(best);
            settle(probe_block_);
            settle(ellipsis_block_);
            settle(probe_text_);
            settle(cuts_);
        }
        if (fonts_->clock() == GlyphClock::Fixed && c.latest.pending_glyphs != 0) {
            if (fonts_->stats().pending_at_paint == pp_before) fonts_->record_pending_at_paint(c.latest.pending_glyphs);
            report_pending("the text of " + named(e), c.latest.pending_glyphs);
            c.reported = true;
        }
    } else if (c.waiting && !c.latest.face_pending && fonts_->revision() != c.revision) {
        // glyphs arrived since: the pending quads get their rectangles once, not every frame
        c.revision = fonts_->revision();
        (void)fill_pending(c.latest, *fonts_);
    }
    if (c.waiting) take_complete(c, e);
    else if (c.grid != pixel_grid_ && pixel_glyphs_ready(c.block, *fonts_, c.style.font_size, e.style().text_outline, pixel_grid_)) c.grid = pixel_grid_;
    return c;
}

void Painter::paint(const Document& doc, DrawList& out) {
    JAGE_PROFILE_ZONE("ui.paint", "ui");
    const PaintScope painting;
    ++frame_;
    texts_painted_ = texts_waiting_ = glyphs_drawn_ = 0;
    pixel_grid_ = doc.pixel_grid();
    out.clear();
    out.set_pixels_per_unit(pixel_grid_ > 0 ? pixel_grid_ : 1.0f);
    paint_element(doc.root(), out, false);
    count_vector_paths(out.vector_stats());
    // A collision can take a plate out of the paint for just a few frames.
    std::erase_if(text_cache_, [&](const auto& pair) { return pair.second.used != frame_ && !pair.second.hidden_plate(doc); });
    // measures and shaped runs not asked for in the last two frames go (a layout runs before the paint of its frame);
    // a measure goes free and keeps its memory while its element still has one in use
    for (auto it = measure_cache_.begin(); it != measure_cache_.end();) {
        bool any = false;
        for (MeasureEntry& k : it->second) { if (k.used + 2 < frame_) k.free = true; if (k.free) { settle(k.block); settle(k.text); } any = any || !k.free; }
        if (!any) it = measure_cache_.erase(it); else ++it;
    }
    std::erase_if(shaped_cache_, [&](const auto& kv) { return kv.second.used + 2 < frame_; });
    // last sizes outlive a text change by a minute of frames: an element not measured for that long has no last size
    std::erase_if(last_size_, [&](const auto& kv) { return kv.second.used + 3600 < frame_; });
    if (const Element* tooltip = doc.draws_tooltip() ? doc.tooltip_element() : nullptr) {
        const Rect safe = doc.safe_rect();
        TextStyle& style = tooltip_text_style_;
        text_style_of(*tooltip, std::max(0.0f, safe.width - 16), style);
        check_faces();
        invalidate_text_blocks();
        bool tooltip_reused = true;
        if (!tooltip_valid_ || tooltip_text_ != tooltip->tooltip() || !same_style(tooltip_style_, style)) {
            shape_text(tooltip->tooltip(), style, *fonts_, scratch(), tooltip_shaped_);
            if (tooltip_shaped_.unit_count() > 0) ++pending_shapes_;
            settle(tooltip_block_);
            layout_shaped_text(tooltip_shaped_, style, *fonts_, scratch(), tooltip_block_);
            settle(tooltip_shaped_);
            settle(tooltip_text_);
            tooltip_text_ = tooltip->tooltip();
            tooltip_style_ = style;
            tooltip_revision_ = fonts_->revision();
            tooltip_valid_ = !tooltip_block_.face_pending;
            tooltip_reused = false;
        } else if (tooltip_block_.pending_glyphs != 0 && fonts_->revision() != tooltip_revision_) {
            tooltip_revision_ = fonts_->revision();
            (void)fill_pending(tooltip_block_, *fonts_);
        }
        const TextBlock& block = tooltip_block_;
        if (fonts_->clock() == GlyphClock::Fixed && block.pending_glyphs != 0) {
            if (tooltip_reused) fonts_->record_pending_at_paint(block.pending_glyphs);
            report_pending("the tooltip of " + named(*tooltip), block.pending_glyphs);
        }
        // drawn whole or not at all: a tooltip whose glyphs are on their way waits for them
        if (block.complete(*fonts_) && pixel_glyphs_ready(block, *fonts_, style.font_size, 0, pixel_grid_)) {
            const Point at = doc.tooltip_position();
            const float w = std::min(safe.width, block.width + 12), h = std::min(safe.height, block.height + 8);
            const Rect r{std::clamp(at.x, safe.x, safe.x + safe.width - w), std::clamp(at.y, safe.y, safe.y + safe.height - h), w, h};
            out.push_clip(r);
            out.rect(r, Color::rgba(0.08f, 0.08f, 0.08f, 1));
            out.text(block, *fonts_, r.x + 6, r.y + 4, Color::rgba(1, 1, 1, 1), style.font_size);
            out.pop_clip();
        } else out.wait_for_text();
    } else {
        tooltip_valid_ = false;
        settle(tooltip_block_);
        settle(tooltip_text_);
    }
    texts_shaped_ = pending_shapes_;
    pending_shapes_ = 0;
    if (fonts_) fonts_->record_profiler_counters();
}

float Painter::Fade::at(float middle) const {
    return std::clamp(std::min(middle - top, bottom - middle) / edge, 0.0f, 1.0f);
}

void Painter::paint_element(const Element& e, DrawList& out, bool focused, bool sorted) {
    const ComputedStyle& s = e.style();
    if (!e.placement_visible() || s.display == Display::None) return;
    const Rect r = e.box().world;
    // --jage-scroll-fade: the lines of a page dissolve towards its top and bottom edge
    const auto fade_of = [this](const Element& at, float& part) {
        part = 1;
        if (fade_.edge <= 0 || at.child_count() != 0) return true;
        const Rect& w = at.box().world;
        part = fade_.at(w.y + w.height / 2);
        if (part > 0) return true;
        if (at.type() != "Label") return false;
        if (w.y < fade_.bottom && w.y + w.height > fade_.top) return true;
        const auto& style = at.style();
        return style.overflow == Overflow::Visible && (!style.height.is_auto() || !style.max_height.is_auto() || at.box().measured_height > w.height);
    };
    float fade;
    if (!fade_of(e, fade)) return;
    const float opacity = s.opacity * fade * (e.placement() ? e.placement()->opacity : 1.0f);
    const bool transformed = s.rotate != 0 || s.scale_x != 1 || s.scale_y != 1;
    const bool clip = s.overflow != Overflow::Visible || e.text_field();
    if (s.overflow != Overflow::Visible && s.box_shadows.empty() && !transformed && !e.text_field() && out.clips_out(r)) return;  // a clipping element outside the clip shows nothing, nor do its children
    if (opacity < 1) out.push_opacity(opacity);
    if (transformed) out.push_transform(s.rotate, s.scale_x, s.scale_y, r.x + s.transform_origin_x.resolve(r.width), r.y + s.transform_origin_y.resolve(r.height));
    const auto decorate = [&out](const Element& at) {
        const auto* doc = at.document();
        if (doc && doc->paint_decoration && at.style().visibility == Visibility::Visible && at.style().opacity > 0) doc->paint_decoration(at, out, at.box().world);
    };
    paint_self(e, out, clip, opacity);
    const Fade outer = fade_;
    if (e.type() == "ScrollView") {
        const float edge = style_number(e, "--jage-scroll-fade");
        fade_ = {r.y - std::max(0.0f, edge - e.box().scroll_y), r.y + r.height, edge};  // a page at its start keeps its first line whole
    }
    if ((sorted && !creates_stacking_context(e)) || !needs_stacking_sort(e)) {
        for (const ElementPtr& c : e.children()) paint_element(*c, out, focused, true);
    } else {
        std::vector<StackingEntry> entries;
        collect_stacking_context(e, entries);
        // an element's mark lies over what stands in it and under what a positive z-index lifts
        std::vector<std::pair<const Element*, float>> open;
        const auto close_to = [&](const Element* parent) {
            for (; !open.empty() && open.back().first != parent; open.pop_back()) {
                const float part = open.back().second;
                if (part < 1) out.push_opacity(part);
                decorate(*open.back().first);
                if (part < 1) out.pop_opacity();
            }
        };
        for (const StackingEntry& entry : entries) {
            close_to(entry.z_index > 0 ? nullptr : entry.element->parent());
            if (entry.is_stacking_context) { paint_element(*entry.element, out, focused); continue; }
            float part;
            if (!fade_of(*entry.element, part)) continue;
            if (part < 1) out.push_opacity(part);
            paint_self(*entry.element, out, false, part);
            if (part < 1) out.pop_opacity();
            if (part > 0) open.emplace_back(entry.element, part);
        }
        close_to(nullptr);
    }
    fade_ = outer;
    if (fade > 0) decorate(e);
    if (clip) out.pop_clip();
    if (transformed) out.pop_transform();
    if (opacity < 1) out.pop_opacity();
}

void Painter::paint_self(const Element& e, DrawList& out, bool clip, float box_opacity) {
    const ComputedStyle& s = e.style();
    const Rect r = e.box().world;
    const bool visible = s.visibility == Visibility::Visible && box_opacity > 0;
    bool image_drawn = false;
    if (visible) {
        for (std::size_t si = s.box_shadows.size(); si-- > 0;)
            if (!s.box_shadows[si].inset) out.box_shadow(r, s.box_shadows[si], s.color, s.border_radius);
        if (e.type() != "InputGlyph") {
            out.rect(r, s.background_color, s.border_radius);
            if (s.background_gradient.valid()) out.gradient(r, s.background_gradient, s.border_radius);
        }
        if (!s.background_image.empty() && images_) {
            TextureRef tex;
            SpriteImage& sp = sprite_;
            const bool found = images_->resolve(s.background_image, tex, nullptr);
            if (found && sprite_rect(*images_, s.background_image, tex, sp)) paint_sprite(out, r, tex, sp, s, s.border_radius, &r);
            else if (found) {
                Rect ir = r;
                if (s.background_scale == ScaleMode::ScaleToFit && tex.width > 0 && tex.height > 0) {
                    const float sc = std::min(r.width / static_cast<float>(tex.width), r.height / static_cast<float>(tex.height));
                    ir.width = static_cast<float>(tex.width) * sc; ir.height = static_cast<float>(tex.height) * sc; ir.x = r.x + (r.width - ir.width) / 2; ir.y = r.y + (r.height - ir.height) / 2;
                }
                const float tw = s.background_size[0] > 0 ? s.background_size[0] : r.width, th = s.background_size[1] > 0 ? s.background_size[1] : r.height;
                if (s.background_slice[0] + s.background_slice[1] + s.background_slice[2] + s.background_slice[3] > 0) out.image_sliced(ir, tex, s.tint, s.background_slice, s.background_slice_scale, s.border_radius, &r, s.background_slice_repeat[0], s.background_slice_repeat[1]);
                else if ((s.background_repeat[0] || s.background_repeat[1] || s.background_size[0] > 0 || s.background_size[1] > 0) && tw > 0 && th > 0) {
                    // tiles of background-size from the top left, repeated as background-repeat says, the last ones cut at the box
                    const float nx = s.background_repeat[0] ? r.width / tw : 1, ny = s.background_repeat[1] ? r.height / th : 1;
                    for (float y = 0; y < ny && y < 512; y += 1)
                        for (float x = 0; x < nx && x < 512; x += 1) {
                            const float w = std::min(tw, r.width - x * tw), h = std::min(th, r.height - y * th);
                            if (w > 0 && h > 0) out.image(Rect{r.x + x * tw, r.y + y * th, w, h}, tex, s.tint, 0, 0, w / tw, h / th, s.border_radius, &r);
                        }
                }
                else if (s.background_scale == ScaleMode::ScaleAndCrop && tex.width > 0 && tex.height > 0) {
                    const float sc = std::max(r.width / static_cast<float>(tex.width), r.height / static_cast<float>(tex.height));
                    const float vw = r.width / (static_cast<float>(tex.width) * sc), vh = r.height / (static_cast<float>(tex.height) * sc);
                    out.image(r, tex, s.tint, 0.5f - vw / 2, 0.5f - vh / 2, 0.5f + vw / 2, 0.5f + vh / 2, s.border_radius, &r);
                } else out.image(ir, tex, s.tint, 0, 0, 1, 1, s.border_radius, &r);
            }
        }
        if (e.type() == "Image" && images_) {
            // the picture fills the content box as background-scale says: stretched, fitted inside, or cropped to fill
            TextureRef tex;
            const Rect cr{r.x + s.padding[3] + s.border_width[3], r.y + s.padding[0] + s.border_width[0], r.width - s.horizontal_padding_border(), r.height - s.vertical_padding_border()};
            SpriteImage& sp = sprite_;
            const std::string_view source = image_source(e);
            const bool found = images_->resolve(source, tex, nullptr);
            if (found && sprite_rect(*images_, source, tex, sp)) { paint_sprite(out, cr, tex, sp, s); image_drawn = tex.key != 0; }
            else if (found) {
                image_drawn = tex.key != 0;
                if (s.background_scale == ScaleMode::StretchToFill || tex.width == 0 || tex.height == 0) out.image(cr, tex, s.tint);
                else if (s.background_scale == ScaleMode::ScaleToFit) {
                    const float sc = std::min(cr.width / static_cast<float>(tex.width), cr.height / static_cast<float>(tex.height));
                    const float w = static_cast<float>(tex.width) * sc, h = static_cast<float>(tex.height) * sc;
                    out.image(Rect{cr.x + (cr.width - w) / 2, cr.y + (cr.height - h) / 2, w, h}, tex, s.tint);
                } else {
                    const float sc = std::max(cr.width / static_cast<float>(tex.width), cr.height / static_cast<float>(tex.height));
                    const float vw = cr.width / (static_cast<float>(tex.width) * sc), vh = cr.height / (static_cast<float>(tex.height) * sc);
                    out.image(cr, tex, s.tint, 0.5f - vw / 2, 0.5f - vh / 2, 0.5f + vw / 2, 0.5f + vh / 2);
                }
            }
        }
        if (e.type() == "InputGlyph") {
            if (const Document* doc = e.document(); doc != nullptr && fonts_ != nullptr) {
                const Rect cr{r.x + s.padding[3] + s.border_width[3], r.y + s.padding[0] + s.border_width[0],
                              std::max(0.0f, r.width - s.horizontal_padding_border()), std::max(0.0f, r.height - s.vertical_padding_border())};
                doc->paint_input_glyph(e, out, *fonts_, cr);
            }
        }
        for (std::size_t si = s.box_shadows.size(); si-- > 0;)
            if (s.box_shadows[si].inset) out.box_shadow(r, s.box_shadows[si], s.color, s.border_radius);
        out.border(r, s.border_color, s.border_width, s.border_radius);
    }
    if (clip) {
        const Rect pad{r.x + s.border_width[3], r.y + s.border_width[0], std::max(0.0f, r.width - s.border_width[1] - s.border_width[3]), std::max(0.0f, r.height - s.border_width[0] - s.border_width[2])};
        float outer_r[4], irx[4], iry[4];
        resolve_corner_radii(s.border_radius, r.width, r.height, outer_r);
        inner_corner_radii(outer_r, s.border_width, r.width, r.height, irx, iry);
        ClipLimit limit = ClipLimit::None;
        out.push_clip(pad, irx, iry, &limit);
        if (limit != ClipLimit::None) {
            const std::uint8_t bit = limit == ClipLimit::Rotated ? 1u : 2u;
            if ((clip_warned_[e.id()] & bit) == 0) {
                clip_warned_[e.id()] |= bit;
                core::emit(core::Severity::Warning, "ui", limit == ClipLimit::Rotated
                    ? named(e) + ": a rotated rounded clip falls back to a rectangular scissor"
                    : named(e) + ": a third nested rounded clip; the outermost rounded clip is dropped");
            }
        }
    }
    if (s.visibility == Visibility::Visible && s.opacity > 0 && (has_text(e) || e.text_field())) {
        const float inner_w = std::max(0.0f, r.width - s.horizontal_padding_border());
        const float inner_h = std::max(0.0f, r.height - s.vertical_padding_border());
        const CacheEntry& shown = block_for(e, inner_w);
        ++texts_painted_;
        if (shown.waiting && !shown.text.empty()) ++texts_waiting_;
        const TextBlock& b = shown.latest;  // the newest layout's pens and advances: the caret and selection never wait for pixels
        float caret_x = 0, caret_y = 0;
        bool caret_rtl = false;
        const float line_height = line_height_of(shown.style, *fonts_);
        if (shown.placeholder) {
            LayoutBox& box = const_cast<Element&>(e).box();
            box.content_width = box.scroll_x = box.scroll_y = 0;
            box.content_height = line_height;
            caret_rtl = b.right_to_left;
        } else if (e.text_field()) {
            const int caret = static_cast<int>(e.display_unit(e.caret()));
            const std::size_t line = b.line_of(caret, e.upstream_);
            caret_y = e.wraps_text() && line < b.lines.size() ? b.lines[line].y : static_cast<float>(line) * line_height;
            const CaretPlace place = b.caret(caret, line);
            caret_x = place.x;
            caret_rtl = place.rtl;
            Element& field = const_cast<Element&>(e);
            LayoutBox& box = field.box();
            box.content_width = b.width;
            box.content_height = std::max(b.height, line_height);
            if (e.wraps_text()) {
                box.scroll_x = 0;
                box.scroll_y = std::clamp(box.scroll_y, 0.0f, std::max(0.0f, box.content_height - inner_h));
            }
            if (e.has_pseudo(Pseudo::Focus) && field.reveal_caret_) {
                if (!e.wraps_text()) box.scroll_x = std::max(0.0f, std::clamp(box.scroll_x, std::min(caret_x, caret_x + 1 - inner_w), caret_x));
                box.scroll_y = e.multiline() ? std::max(0.0f, std::clamp(box.scroll_y, std::min(caret_y, caret_y + line_height - inner_h), caret_y)) : 0;
                field.reveal_caret_ = false;
            }
        }
        // a block's origin in the content box by its own size: the newest layout's for the caret, the kept block's for its quads
        const auto origin = [&](const TextBlock& blk, float& ox, float& oy) {
            ox = r.x + s.padding[3] + s.border_width[3];
            oy = r.y + s.padding[0] + s.border_width[0];
            if (!e.multiline() && (s.vertical_align == VerticalAlign::Middle || e.type() == "Button" || e.text_field())) oy += (inner_h - blk.height) / 2;
            else if (!e.multiline() && s.vertical_align == VerticalAlign::Bottom) oy += inner_h - blk.height;
            const float share = align_share(s.text_align, s.direction, blk);
            if (e.type() == "Button" && s.text_align == TextAlign::Left && blk.width < inner_w) ox += (inner_w - blk.width) / 2;  // buttons centre their label
            // an unwrapped block is as wide as its longest line: it aligns in the box (centred or right past both edges when wider)
            else if (s.white_space == WhiteSpace::NoWrap) ox += (inner_w - blk.width) * share;
            // a wrapped block aligned itself in its wrap width, which the box on the pixel grid may exceed
            if (shown.style.max_width > 0) ox += (inner_w - shown.style.max_width) * share;
        };
        float tx = 0, ty = 0, bx = 0, by = 0;
        origin(b, tx, ty);
        origin(shown.block, bx, by);
        if (shown.placeholder) tx = r.x + s.padding[3] + s.border_width[3] + inner_w * align_share(s.text_align, s.direction, b);
        shown.align_shift = tx - (r.x + s.padding[3] + s.border_width[3]);  // the hit test reads the same pens from the same origin
        if (e.text_field()) { tx -= e.box().scroll_x; ty -= e.box().scroll_y; bx -= e.box().scroll_x; by -= e.box().scroll_y; }
        if (e.selection_anchor() != e.caret() && e.enabled() && ((e.type() == "TextField" && e.has_pseudo(Pseudo::Focus)) || e.has_class("jage-dropdown__filter"))) {
            const int lo = static_cast<int>(e.display_unit(std::min(e.caret(), e.selection_anchor())));
            const int hi = static_cast<int>(e.display_unit(std::max(e.caret(), e.selection_anchor())));
            const Color& edge = s.border_color[0];
            const Color sel = e.text_field() && edge.a > 0 ? Color::rgba(edge.r, edge.g, edge.b, 0.35f) : Color::rgba(s.color.r, s.color.g, s.color.b, 0.25f);
            for (std::size_t li = b.line_of(lo); li < b.lines.size(); ++li) {
                const TextLine& ln = b.lines[li];
                if (ln.first_unit >= hi) break;
                const int a = std::max(lo, ln.first_unit), z = std::min(hi, ln.end_unit);
                if (a < z) {
                    const float x0 = std::min(b.caret_x(a, li), b.caret_x(z, li)), x1 = std::max(b.caret_x(a, li), b.caret_x(z, li));
                    const float y = e.wraps_text() ? ln.y : static_cast<float>(li) * line_height;
                    if (x1 > x0) out.rect(Rect{tx + x0, ty + y, x1 - x0, line_height}, sel);
                }
            }
        }
        // the last complete block until the newest is complete: a new text is absent, a changed one keeps its last
        if (shown.has_block) {
            const std::span<const GlyphQuad> glyphs = shown.block.glyphs;
            Color ink = s.color;
            if (shown.placeholder && !e.custom_style().try_get("--fg-dim", ink)) ink.a *= 0.65f;
            const auto draw = [&](std::span<const GlyphQuad> run) {
                for (const GlyphQuad& q : run) glyphs_drawn_ += !q.pending && q.w > 0 ? 1u : 0u;
                out.text_glyphs(run, *fonts_, bx, by, ink, s.font_size, s.text_outline, s.text_outline_color, s.text_shadow, s.text_shadow_color, s.text_shadow_offset[0], s.text_shadow_offset[1], shown.grid);
            };
            if (fade_.edge > 0 && shown.block.lines.size() > 1 && e.child_count() == 0 && e.type() == "Label") {
                // Replace the box opacity for the ink alone, keeping every ancestor's opacity.
                if (box_opacity < 1) out.pop_opacity();
                const auto centre = [by](const TextLine& line) { return by + line.y + line.height / 2; };
                const auto& lines = shown.block.lines;
                auto first = std::ranges::upper_bound(lines, fade_.top, {}, centre);
                for (auto it = first; it != lines.end() && centre(*it) < fade_.bottom; ++it) {
                    if (it->glyph_count == 0) continue;
                    const float opacity = s.opacity * fade_.at(centre(*it));
                    if (opacity < 1) out.push_opacity(opacity);
                    draw(glyphs.subspan(it->first_glyph, it->glyph_count));
                    if (opacity < 1) out.pop_opacity();
                }
                if (box_opacity < 1) out.push_opacity(box_opacity);
            } else if (visible) draw(glyphs);
        }
        if (e.text_field() && e.has_pseudo(Pseudo::Focus) && e.enabled()) {
            // the final position on the device pixels, kept inside the field's content box (a right-aligned field's end)
            Rect caret = caret_rect(tx + caret_x, ty + caret_y, line_height, pixel_grid_, caret_rtl);
            const float grid = pixel_grid_ > 0 ? pixel_grid_ : 1.0f, left = r.x + s.padding[3] + s.border_width[3];
            const float lo = std::ceil(left * grid - 0.001f) / grid, hi = std::floor((left + inner_w) * grid + 0.001f) / grid - caret.width;
            if (hi >= lo) caret.x = std::clamp(caret.x, lo, hi);
            out.rect(caret, s.color);
        }
        Rect sb_track, sb_thumb;
        float sb_max = 0;
        if (e.multiline_scrollbar(sb_track, sb_thumb, sb_max)) {
            out.rect(Rect{r.x + sb_track.x, r.y + sb_track.y, sb_track.width, sb_track.height}, Color::rgba(s.color.r, s.color.g, s.color.b, 0.12f));
            out.rect(Rect{r.x + sb_thumb.x, r.y + sb_thumb.y, sb_thumb.width, sb_thumb.height}, Color::rgba(s.color.r, s.color.g, s.color.b, 0.45f));
        }
    }
    // a scroller arrow: a triangle, in the button's text colour
    if (visible && (e.has_class("jage-scroller__low-button") || e.has_class("jage-scroller__high-button")) && r.width > 0 && r.height > 0) {
        const bool up = e.has_class("jage-scroller__low-button");
        const float x0 = r.x + r.width * (7.0f / 24.0f), x1 = r.x + r.width * (17.0f / 24.0f), xm = r.x + r.width * 0.5f;
        const float ya = r.y + r.height * (up ? 9.0f / 24.0f : 15.0f / 24.0f), yb = r.y + r.height * (up ? 19.0f / 24.0f : 5.0f / 24.0f);
        const float tri[] = {xm, ya, x1, yb, x0, yb};
        // a horizontal scroller's arrows point left and right: the same triangle turned a quarter about the button's centre
        const bool sideways = e.parent() != nullptr && e.parent()->has_class("jage-scroller--horizontal");
        float turned[6];
        for (int i = 0; i < 3; ++i) { const float dx = tri[2 * i] - xm, dy = tri[2 * i + 1] - (r.y + r.height * 0.5f); turned[2 * i] = xm + dy * r.width / r.height; turned[2 * i + 1] = r.y + r.height * 0.5f + dx * r.height / r.width; }
        out.polygon(sideways ? turned : tri, s.color);
    }
    // a check box says its state by a shape: the tick, or the dash of a mixed one; a game's own background image replaces it
    if (const Element* box = e.parent(); visible && box != nullptr && box->type() == "Toggle" && e.has_class("jage-toggle__checkmark") && s.background_image.empty()) {
        if (box->has_class("jage-toggle--mixed")) detail::draw_sign(out, r, detail::kDash, 0.14f, s.color);
        else if (box->checked()) detail::draw_sign(out, r, detail::kTick, 0.14f, s.color);
    }
    if (e.on_paint && visible && !(image_drawn && e.has_class("jage-thumb-fallback"))) {
        const auto* previous_fonts = out.paint_fonts_;
        out.paint_fonts_ = fonts_.get();
        e.on_paint(const_cast<Element&>(e), out, Rect{r.x + s.padding[3] + s.border_width[3], r.y + s.padding[0] + s.border_width[0], std::max(0.0f, r.width - s.horizontal_padding_border()), std::max(0.0f, r.height - s.vertical_padding_border())});
        out.paint_fonts_ = previous_fonts;
    }
}

}  // namespace jage::ui
