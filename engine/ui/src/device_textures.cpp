#include "jage/ui/device_textures.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>
#include <utility>

#include "jage/core/profiler.hpp"
#include "jage/core/project_keys.hpp"
#include "jage/core/saturate.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::ui {

namespace {
constexpr std::string_view kUiKeys[] = {"image_copy_bytes_per_frame", "image_staging_bytes", "system_font_weights"};
JAGE_SETTINGS_SECTION("ui", kUiKeys);
}  // namespace

DeviceTextures::~DeviceTextures() {
    for (auto& [key, ip] : in_place_) {
        if (device_.alive(ip.texture) && !(shown_.contains(key) && shown_[key] == ip.texture)) device_.destroy(ip.texture);
        for (const Staging& st : ip.staging) if (device_.alive(st.buffer)) device_.destroy(st.buffer);
    }
    for (const auto& [key, rq] : requests_) uploads_.cancel(rq.ticket);
    for (const auto& [key, t] : shown_) if (device_.alive(t)) device_.destroy(t);
    for (const auto& [key, p] : pages_) if (device_.alive(p.texture)) device_.destroy(p.texture);
    for (const auto& [key, t] : atlases_) if (device_.alive(t)) device_.destroy(t);
    for (const rhi::TextureHandle t : gone_) if (device_.alive(t)) device_.destroy(t);
}

std::uint32_t image_mip_levels(std::uint32_t width, std::uint32_t height) noexcept {
    std::uint32_t levels = 1;
    for (std::uint32_t e = std::max(width, height); e > 1; e >>= 1) ++levels;
    return levels;
}

std::size_t image_mip_chain_bytes(std::uint32_t width, std::uint32_t height) noexcept {
    std::size_t bytes = 0;
    for (std::uint32_t l = 0; l < image_mip_levels(width, height); ++l) bytes += static_cast<std::size_t>(std::max(1u, width >> l)) * std::max(1u, height >> l) * 4u;
    return bytes;
}

void append_image_mips(std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t>& rgba) {
    if (width == 0 || height == 0 || rgba.size() != static_cast<std::size_t>(width) * height * 4u) return;
    const std::uint32_t levels = image_mip_levels(width, height);
    rgba.resize(image_mip_chain_bytes(width, height));
    std::size_t src = 0, dst = static_cast<std::size_t>(width) * height * 4u;
    std::uint32_t sw = width, sh = height;
    for (std::uint32_t l = 1; l < levels; ++l) {
        const std::uint32_t dw = std::max(1u, sw >> 1), dh = std::max(1u, sh >> 1);
        for (std::uint32_t y = 0; y < dh; ++y)
            for (std::uint32_t x = 0; x < dw; ++x) {
                // an odd edge repeats its last texel; colour is weighted by alpha so a transparent texel adds no colour
                std::uint32_t a = 0, rgb[3] = {0, 0, 0}, plain[3] = {0, 0, 0};
                for (std::uint32_t j = 0; j < 2; ++j)
                    for (std::uint32_t i = 0; i < 2; ++i) {
                        const std::size_t at = src + (static_cast<std::size_t>(std::min(2 * y + j, sh - 1)) * sw + std::min(2 * x + i, sw - 1)) * 4u;
                        const std::uint32_t ta = rgba[at + 3];
                        a += ta;
                        for (std::size_t c = 0; c < 3; ++c) { const std::uint32_t v = rgba[at + c]; rgb[c] += v * ta; plain[c] += v; }
                    }
                std::uint8_t* out = rgba.data() + dst + (static_cast<std::size_t>(y) * dw + x) * 4u;
                for (std::size_t c = 0; c < 3; ++c) out[c] = static_cast<std::uint8_t>(a != 0 ? (rgb[c] + a / 2) / a : (plain[c] + 2) / 4);
                out[3] = static_cast<std::uint8_t>((a + 2) / 4);
            }
        src = dst;
        dst += static_cast<std::size_t>(dw) * dh * 4u;
        sw = dw;
        sh = dh;
    }
}

void DeviceTextures::set_image(std::uint64_t key, std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> rgba) {
    if (key == 0 || width == 0 || height == 0) return;
    if (const auto it = requests_.find(key); it != requests_.end()) {
        uploads_.cancel(it->second.ticket);
        requests_.erase(it);
    }
    append_image_mips(width, height, rgba);
    rhi::TextureDesc td;
    td.width = width;
    td.height = height;
    td.mips = image_mip_levels(width, height);
    td.format = rhi::Format::RGBA8Unorm;
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless;
    td.name = "ui-image";
    const rhi::FrameUploads::Ticket t = uploads_.texture(td, std::move(rgba));
    if (t != 0) requests_[key] = Request{t, width, height};
}

void DeviceTextures::await(std::uint64_t key) {
    if (key != 0 && !requests_.contains(key)) requests_[key] = Request{};
}

void DeviceTextures::forget(std::uint64_t key) {
    if (const auto it = requests_.find(key); it != requests_.end()) {
        uploads_.cancel(it->second.ticket);
        requests_.erase(it);
    }
    if (const auto it = in_place_.find(key); it != in_place_.end()) {
        const auto shown = shown_.find(key);
        if (device_.alive(it->second.texture) && (shown == shown_.end() || shown->second != it->second.texture)) device_.destroy(it->second.texture);
        it->second.texture = {};
        drop_in_place(it->second);
        in_place_.erase(it);
    }
    if (const auto it = shown_.find(key); it != shown_.end()) {
        if (device_.alive(it->second)) device_.destroy(it->second);
        shown_.erase(it);
    }
}

void DeviceTextures::withdraw(std::uint64_t key) {
    if (const auto it = requests_.find(key); it != requests_.end() && it->second.ticket == 0) requests_.erase(it);
}

void DeviceTextures::pending_keys(std::vector<std::uint64_t>& out) const {
    for (const auto& [key, rq] : requests_) out.push_back(key);
}

void DeviceTextures::awaited_keys(std::vector<std::uint64_t>& out) const {
    for (const auto& [key, rq] : requests_) if (rq.ticket == 0) out.push_back(key);
}

rhi::TextureHandle DeviceTextures::image(std::uint64_t key) const noexcept {
    const auto it = shown_.find(key);
    return it != shown_.end() ? it->second : rhi::TextureHandle{};
}

bool DeviceTextures::has_image(std::uint64_t key) const noexcept { return shown_.contains(key) || requests_.contains(key); }

bool DeviceTextures::pending(std::uint64_t key) const noexcept { return requests_.contains(key); }

void DeviceTextures::take_ready() {
    for (auto it = requests_.begin(); it != requests_.end();) {
        if (!uploads_.ready(it->second.ticket)) { ++it; continue; }
        const rhi::TextureHandle t = uploads_.take(it->second.ticket);
        if (t.valid()) {
            // the last texture goes once the new one is recorded: a frame in flight still reads the old one, destroy is frame-fenced
            if (const auto old = shown_.find(it->first); old != shown_.end() && device_.alive(old->second)) device_.destroy(old->second);
            shown_[it->first] = t;
            uploaded_.fetch_add(1, std::memory_order_relaxed);
        }
        it = requests_.erase(it);
    }
}

// A page at load: created with its pixels, its glyphs drawable at once.
void DeviceTextures::page_with_data(const FontSet& fonts, GlyphSet& set, std::uint32_t face, std::uint32_t page) {
    const FontFace& f = fonts.face(face);
    const std::uint64_t key = f.page_key(page);
    if (pages_.contains(key)) return;
    std::vector<std::uint8_t> pixels;
    rhi::TextureDesc td;
    bool color = false;
    std::uint64_t since = 0;
    if (!f.snapshot_page(page, pixels, td.width, td.height, color, since) || td.width == 0) return;
    td.format = color ? rhi::Format::RGBA8Unorm : rhi::Format::R8Unorm;
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
    td.name = color ? "ui-glyph-colour" : "ui-glyph-sdf";
    td.upload_state = rhi::ResourceState::ShaderRead;
    rhi::note_object("glyph page", f.family + " page " + std::to_string(page));
    pages_[key] = PageTexture{device_.create_texture(td, pixels), since};
    set.taken = std::max(set.taken, since);
    ++glyph_uploads_.pages_with_data;
}

void DeviceTextures::take_glyphs_at_load(const FontSet& fonts) {
    GlyphSet& set = glyph_sets_[fonts.serial()];
    if (set.feed != nullptr) return;
    set.feed = fonts.attach_feed(true);
    for (std::size_t i = 0; i < fonts.count(); ++i)
        for (std::size_t p = 0, n = fonts.face(i).page_count(); p < n; ++p) page_with_data(fonts, set, static_cast<std::uint32_t>(i), static_cast<std::uint32_t>(p));
}

// A page the device lacks: made empty, cleared and copied in bands; its glyphs draw once the band of `seq` is recorded.
void DeviceTextures::page_in_bands(const FontSet& fonts, GlyphSet& set, std::uint32_t face, std::uint32_t page, std::uint64_t seq) {
    const FontFace& f = fonts.face(face);
    const std::uint64_t key = f.page_key(page);
    if (pages_.contains(key)) return;
    std::vector<std::uint8_t> pixels;
    rhi::TextureDesc td;
    bool color = false;
    std::uint64_t since = 0;
    if (!f.snapshot_page(page, pixels, td.width, td.height, color, since) || td.width == 0) return;
    td.format = color ? rhi::Format::RGBA8Unorm : rhi::Format::R8Unorm;
    td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest | rhi::TextureUsage::RenderTarget;
    td.name = color ? "ui-glyph-colour" : "ui-glyph-sdf";
    rhi::note_object("glyph page", f.family + " page " + std::to_string(page));
    const rhi::TextureHandle t = device_.create_texture(td);
    // the snapshot holds every change up to `since`: a rectangle placed before it is in the band, never copied again
    pages_[key] = PageTexture{t, since};
    set.taken = std::max(set.taken, since);
    if (!t.valid()) return;
    to_clear_.push_back(t);
    ++glyph_uploads_.pages_cleared;
    const std::size_t row = static_cast<std::size_t>(td.width) * (color ? 4u : 1u);
    std::size_t used = pixels.size() / row;
    while (used > 0 && std::all_of(pixels.begin() + static_cast<std::ptrdiff_t>((used - 1) * row), pixels.begin() + static_cast<std::ptrdiff_t>(used * row), [](std::uint8_t v) { return v == 0; })) --used;
    if (used == 0) return;
    pixels.resize(used * row);
    const std::uint64_t bytes = pixels.size();
    const rhi::FrameUploads::Ticket ticket = uploads_.copy(t, rhi::TextureRegion{0, 0, 0, 0, 0, td.width, static_cast<std::uint32_t>(used), 1}, std::move(pixels), rhi::ResourceState::ShaderRead, rhi::ResourceState::ShaderRead, true);
    if (ticket == 0) return;
    set.copies.emplace_back(seq, ticket);
    glyph_uploads_.bytes += bytes;
    ++glyph_uploads_.bands;
}

void DeviceTextures::sync_glyphs(const FontSet& fonts) {
    GlyphSet& set = glyph_sets_[fonts.serial()];
    const bool first = set.feed == nullptr;
    if (first) set.feed = fonts.attach_feed();
    std::vector<GlyphPageEvent> events;
    set.feed->take(events);
    // a set this device never saw at load: its pages come in bands and its glyphs wait for them (the feed starts at change 0)
    if (first)
        for (std::size_t i = 0; i < fonts.count(); ++i)
            for (std::size_t p = 0, n = fonts.face(i).page_count(); p < n; ++p) {
                ++glyph_uploads_.unseen_pages;
                page_in_bands(fonts, set, static_cast<std::uint32_t>(i), static_cast<std::uint32_t>(p), 1);
            }
    for (const GlyphPageEvent& e : events) {
        set.taken = std::max(set.taken, e.seq);
        if (e.face >= fonts.count()) continue;
        const FontFace& f = fonts.face(e.face);
        if (e.change == GlyphPageChange::Gone) {
            const auto first_page = pages_.lower_bound(f.page_key(0)), end = pages_.upper_bound(f.page_key(0xFFFF));
            for (auto it = first_page; it != end; ++it) {
                std::erase(to_clear_, it->second.texture);
                gone_.push_back(it->second.texture);
            }
            pages_.erase(first_page, end);
            continue;
        }
        const std::uint64_t key = f.page_key(e.page);
        const auto it = pages_.find(key);
        if (e.change == GlyphPageChange::NewPage) {
            if (it != pages_.end()) continue;
            // empty and defined: a render pass clears it ahead of its first copy (the RHI clears through a pass only)
            rhi::TextureDesc td;
            td.width = e.width;
            td.height = e.height;
            const bool color = e.color;
            td.format = color ? rhi::Format::RGBA8Unorm : rhi::Format::R8Unorm;
            td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest | rhi::TextureUsage::RenderTarget;
            td.name = color ? "ui-glyph-colour" : "ui-glyph-sdf";
            rhi::note_object("glyph page", f.family + " page " + std::to_string(e.page));
            const rhi::TextureHandle t = device_.create_texture(td);
            pages_[key] = PageTexture{t, e.seq};
            if (t.valid()) to_clear_.push_back(t);
            ++glyph_uploads_.pages_cleared;
            continue;
        }
        if (it == pages_.end()) {
            page_in_bands(fonts, set, e.face, e.page, e.seq);
            continue;
        }
        if (e.change == GlyphPageChange::Derived) continue;
        if (e.seq <= it->second.since || e.width == 0 || e.height == 0) continue;
        std::vector<std::uint8_t> rows;
        if (!f.page_rect(e.page, e.x, e.y, e.width, e.height, rows)) continue;
        const std::uint64_t bytes = rows.size();
        const rhi::FrameUploads::Ticket t = uploads_.copy(it->second.texture, rhi::TextureRegion{0, 0, e.x, e.y, 0, e.width, e.height, 1}, std::move(rows), rhi::ResourceState::ShaderRead, rhi::ResourceState::ShaderRead, true);
        if (t == 0) continue;
        set.copies.emplace_back(e.seq, t);
        ++glyph_uploads_.rectangles;
        glyph_uploads_.bytes += bytes;
    }
    glyphs_recorded();
    if (!gone_.empty() && !glyphs_pending()) {
        for (const rhi::TextureHandle t : gone_) if (device_.alive(t)) device_.destroy(t);
        gone_.clear();
    }
}

rhi::TextureHandle DeviceTextures::glyph_page(std::uint64_t key) const noexcept {
    const auto it = pages_.find(key);
    if (it != pages_.end()) return it->second.texture;
    const auto atlas = atlases_.find(key);
    return atlas != atlases_.end() ? atlas->second : rhi::TextureHandle{};
}

void DeviceTextures::take_atlases(const FontSet& fonts) {
    for (std::size_t i = 0; i < fonts.count(); ++i) {
        const FontFace& f = fonts.face(i);
        if (f.atlas.width == 0 || atlases_.contains(f.texture_key)) continue;
        rhi::TextureDesc td;
        td.width = f.atlas.width;
        td.height = f.atlas.height;
        td.format = rhi::Format::R8Unorm;
        td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
        td.name = "ui-font-atlas";
        td.upload_state = rhi::ResourceState::ShaderRead;
        rhi::note_object("font atlas", f.family);
        atlases_.emplace(f.texture_key, device_.create_texture(td, f.atlas.pixels));
        ++glyph_uploads_.atlases;
    }
}

bool DeviceTextures::glyphs_pending() const noexcept {
    if (!to_clear_.empty()) return true;
    for (const auto& [serial, set] : glyph_sets_) if (!set.copies.empty()) return true;
    return false;
}

// A glyph is ready once its page change is recorded: the feed learns the newest change before the first copy still on its way.
void DeviceTextures::glyphs_recorded() {
    for (auto& [serial, set] : glyph_sets_) {
        while (!set.copies.empty() && uploads_.ready(set.copies.front().second)) set.copies.pop_front();
        if (set.feed) set.feed->recorded(set.copies.empty() ? set.taken : set.copies.front().first - 1);
    }
}

// In-place keys (manual 13, "Images") -----------------------------------------------------------------------------------------------

namespace {
std::uint8_t unorm8(float v) noexcept {
    const float c = v != v ? 0.0f : std::clamp(v, 0.0f, 1.0f);  // NaN reads as 0
    return static_cast<std::uint8_t>(core::saturate_cast<long>(std::round(c * 255.0f)));
}
}  // namespace

ImageCopyLimits image_copy_limits_for_family(std::string_view family) noexcept { return family == "mobile" ? kMobileImageCopyLimits : ImageCopyLimits{}; }

ImageCopyLimits image_copy_limits_from_json(const core::json::Value& ui_settings, ImageCopyLimits base, std::vector<std::string>& issues) {
    const auto take = [&](std::string_view key, std::uint64_t& out) {
        const core::json::Value* v = ui_settings.find(key);
        if (v == nullptr) return;
        if (!v->is_number() || v->as_double() < 1 || v->as_double() != std::floor(v->as_double()) || v->as_double() > 9.0e15) {
            issues.push_back("ui." + std::string(key) + " is a whole number of bytes above 0");
            return;
        }
        out = static_cast<std::uint64_t>(v->as_double());
    };
    take("image_copy_bytes_per_frame", base.copy_bytes_per_frame);
    take("image_staging_bytes", base.staging_bytes);
    return base;
}

void DeviceTextures::drop_in_place(InPlace& ip) {
    for (const Staging& st : ip.staging) {
        if (device_.alive(st.buffer)) device_.destroy(st.buffer);
        copies_.staging_bytes -= std::min<std::uint64_t>(copies_.staging_bytes, static_cast<std::uint64_t>(ip.pitch) * ip.height);
        if (copies_.staging_buffers > 0) --copies_.staging_buffers;
    }
    ip.staging.clear();
    ip.staged = -1;
}

bool DeviceTextures::stage_copy(std::uint64_t key, std::uint32_t width, std::uint32_t height, std::span<const std::uint8_t> bytes, bool floats) {
    const std::size_t texel = floats ? 16u : 4u;
    if (key == 0 || width == 0 || height == 0 || bytes.size() < static_cast<std::size_t>(width) * height * texel) return false;
    JAGE_PROFILE_ZONE("ui.image.upload", "ui");
    if (const auto it = requests_.find(key); it != requests_.end()) {  // a banded create of this key gives way to the copy
        uploads_.cancel(it->second.ticket);
        requests_.erase(it);
    }
    InPlace& ip = in_place_[key];
    if (ip.width != width || ip.height != height || ip.floats != floats || !device_.alive(ip.texture)) {
        // first show or a new size: a texture without data, filled by the whole copy of the same record; the old one draws until then
        drop_in_place(ip);
        const auto shown = shown_.find(key);
        if (device_.alive(ip.texture) && (shown == shown_.end() || shown->second != ip.texture)) device_.destroy(ip.texture);
        rhi::TextureDesc td;
        td.width = width;
        td.height = height;
        td.format = rhi::Format::RGBA8Unorm;
        td.usage = rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless | rhi::TextureUsage::CopyDest;
        td.name = "ui-image";
        ip.texture = device_.create_texture(td);
        if (!ip.texture.valid()) return false;
        ++copies_.textures_made;
        ip.fresh = true;
        ip.width = width;
        ip.height = height;
        ip.pitch = rhi::texture_copy_pitch(width * 4u);
        ip.floats = floats;
    }
    const std::uint64_t size = static_cast<std::uint64_t>(ip.pitch) * height;
    const std::uint64_t now = device_.frame_index(), in_flight = device_.frames_in_flight();
    int at = ip.staged;  // a copy not recorded yet takes the newest pixels in its own buffer
    for (std::size_t i = 0; at < 0 && i < ip.staging.size(); ++i)
        if (!ip.staging[i].ever_recorded || ip.staging[i].recorded + in_flight <= now) at = static_cast<int>(i);
    if (at < 0) {
        if (ip.staging.size() >= in_flight || copies_.staging_bytes + size > limits_.staging_bytes) {
            ++copies_.skipped;
            device_.count_ui_image_copies(0, 0, 0, 1);
            return false;
        }
        rhi::BufferDesc bd;
        bd.size = size;
        bd.memory = rhi::MemoryKind::Upload;
        bd.usage = rhi::BufferUsage::CopySource;
        bd.name = "ui-image-staging";
        const rhi::BufferHandle b = device_.create_buffer(bd);
        if (!b.valid()) return false;
        ip.staging.push_back(Staging{b, 0, false});
        copies_.staging_bytes += size;
        ++copies_.staging_buffers;
        at = static_cast<int>(ip.staging.size() - 1);
    }
    auto* mapped = static_cast<std::uint8_t*>(device_.map(ip.staging[static_cast<std::size_t>(at)].buffer));
    if (mapped == nullptr) return false;
    const std::size_t row_in = static_cast<std::size_t>(width) * texel;
    for (std::uint32_t y = 0; y < height; ++y) {
        std::uint8_t* dst = mapped + static_cast<std::size_t>(y) * ip.pitch;
        const std::uint8_t* src = bytes.data() + static_cast<std::size_t>(y) * row_in;
        if (!floats) {
            std::memcpy(dst, src, row_in);
            continue;
        }
        for (std::uint32_t x = 0; x < width * 4u; ++x) {
            float v = 0.0f;
            std::memcpy(&v, src + static_cast<std::size_t>(x) * 4u, 4);
            dst[x] = unorm8(v);
        }
    }
    device_.unmap(ip.staging[static_cast<std::size_t>(at)].buffer);
    if (ip.staged < 0) ip.order = ++stage_order_;  // a waiting key keeps its place
    ip.staged = at;
    return true;
}

void DeviceTextures::record_copies(rhi::CommandList& list, std::span<const std::uint64_t> keys, bool bounded) {
    if (!device_.takes_work()) return;
    const std::uint64_t now = device_.frame_index();
    if (now != copy_frame_) {
        copy_frame_ = now;
        copy_spent_ = 0;
        copied_this_frame_ = false;
    }
    std::vector<std::pair<std::uint64_t, std::uint64_t>> due;  // order, key
    for (const auto& [key, ip] : in_place_)
        if (ip.staged >= 0 && (keys.empty() || std::find(keys.begin(), keys.end(), key) != keys.end())) due.emplace_back(ip.order, key);
    std::sort(due.begin(), due.end());
    for (const auto& [order, key] : due) {
        InPlace& ip = in_place_[key];
        const std::uint64_t bytes = static_cast<std::uint64_t>(ip.pitch) * ip.height;
        // the frame's first copy always goes; the others while the frame's copies stay inside the bound, the rest the next frame
        if (bounded && copied_this_frame_ && copy_spent_ + bytes > limits_.copy_bytes_per_frame) {
            if (ip.deferred_in != now) {
                ip.deferred_in = now;
                ++copies_.deferred;
                device_.count_ui_image_copies(0, 0, 1, 0);
            }
            continue;
        }
        JAGE_PROFILE_ZONE("ui.image.upload", "ui");
        Staging& st = ip.staging[static_cast<std::size_t>(ip.staged)];
        const rhi::TextureBarrier to_copy[] = {{ip.texture, ip.fresh ? rhi::ResourceState::Undefined : rhi::ResourceState::ShaderRead, rhi::ResourceState::CopyDest}};
        list.barrier(to_copy, {});
        list.copy_buffer_to_texture(st.buffer, 0, ip.pitch, ip.texture, rhi::TextureRegion{0, 0, 0, 0, 0, ip.width, ip.height, 1});
        const rhi::TextureBarrier to_read[] = {{ip.texture, rhi::ResourceState::CopyDest, rhi::ResourceState::ShaderRead}};
        list.barrier(to_read, {});
        st.recorded = now;
        st.ever_recorded = true;
        ip.staged = -1;
        ip.fresh = false;
        ip.last_copy = now;
        if (const auto shown = shown_.find(key); shown == shown_.end() || shown->second != ip.texture) {
            // the last texture goes once the new one is recorded: a frame in flight still reads the old one, destroy is frame-fenced
            if (shown != shown_.end() && device_.alive(shown->second)) device_.destroy(shown->second);
            shown_[key] = ip.texture;
            uploaded_.fetch_add(1, std::memory_order_relaxed);
        }
        copy_spent_ += bytes;
        copied_this_frame_ = true;
        copies_.bytes += bytes;
        ++copies_.copies;
        device_.count_ui_image_copies(bytes, 1, 0, 0);
    }
    // staging of a key that has not been copied for 120 frames goes; a buffer holding a staged copy stays
    for (auto& [key, ip] : in_place_)
        if (ip.staged < 0 && !ip.staging.empty() && ip.last_copy + kImageStagingIdleFrames <= now) drop_in_place(ip);
}

std::uint64_t DeviceTextures::record(rhi::CommandList& list, rhi::FrameUploads::Mode mode) {
    if (!device_.takes_work()) return 0;
    for (const rhi::TextureHandle t : to_clear_) {
        if (!device_.alive(t)) continue;
        const rhi::TextureBarrier to_target[] = {{t, rhi::ResourceState::Common, rhi::ResourceState::RenderTarget}};
        list.barrier(to_target, {});
        rhi::RenderPassDesc rp;
        rp.name = "ui-glyph-page-clear";
        rp.color_count = 1;
        rp.colors[0].texture = t;
        rp.colors[0].load = rhi::LoadOp::Clear;
        rp.colors[0].clear[0] = rp.colors[0].clear[1] = rp.colors[0].clear[2] = rp.colors[0].clear[3] = 0;
        list.begin_render_pass(rp);
        list.end_render_pass();
        const rhi::TextureBarrier to_read[] = {{t, rhi::ResourceState::RenderTarget, rhi::ResourceState::ShaderRead}};
        list.barrier(to_read, {});
    }
    to_clear_.clear();
    if (requests_.empty() && !glyphs_pending()) {
        record_copies(list, {}, mode == rhi::FrameUploads::Mode::Bounded);
        return 0;
    }
    if (device_.frame_index() != frame_) {
        frame_ = device_.frame_index();
        spent_ = 0;
    }
    std::uint64_t bytes = 0;
    // glyph copies and new images' bands inside the UI bound first, the in-place copies after, outside it (manual 13, "Images")
    if (mode != rhi::FrameUploads::Mode::Bounded || spent_ < bound_) {
        if (mode == rhi::FrameUploads::Mode::Bounded) uploads_.set_bound(bound_ - spent_);
        bytes = uploads_.record(list, mode);
        spent_ += bytes;
        take_ready();
        glyphs_recorded();
    }
    record_copies(list, {}, mode == rhi::FrameUploads::Mode::Bounded);
    return bytes;
}

void DeviceTextures::settle() {
    const bool staged = std::any_of(in_place_.begin(), in_place_.end(), [](const auto& e) { return e.second.staged >= 0; });
    if (requests_.empty() && !glyphs_pending() && !staged) return;
    if (!device_.takes_work()) return;
    rhi::CommandList* list = device_.create_command_list(rhi::QueueType::Graphics, "ui-uploads");
    if (list == nullptr) return;
    list->begin();
    (void)record(*list, rhi::FrameUploads::Mode::Unbounded);
    list->end();
    rhi::CommandList* const lists[] = {list};
    (void)device_.submit(rhi::QueueType::Graphics, lists);
    device_.destroy_command_list(list);
}

}  // namespace jage::ui
