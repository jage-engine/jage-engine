// The UI service: documents, elements, events, styles, bindings and painting over jage::ui (manual chapters 13 and 22).
#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <thread>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <mutex>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "internal.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/ui/canvas_requests.hpp"
#include "jage/ui/navigation_input.hpp"
#include "jage/audio/audio.hpp"
#include "jage/ui/panel_settings.hpp"
#include "jage/ui/sounds.hpp"
#include "ui_faults.hpp"
#include "jage/assets/assets.hpp"
#include "jage/build/build.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/vector.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/platform/file.hpp"
#include "jage/core/json.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/step_depth.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/pointer.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scripting/managed_call.hpp"
#include "jage/ui/input_glyphs.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/scripting/scripting.hpp"
#include "jage/text/localization.hpp"
#include "jage/text/unicode.hpp"
#include "jage/ui/binding.hpp"
#include "jage/ui/canvas.hpp"
#include "jage/ui/credits.hpp"
#include "jage/ui/device_textures.hpp"
#include "jage/ui/document.hpp"
#include "jage/ui/layout.hpp"
#include "jage/ui/markup.hpp"
#include "jage/ui/painter.hpp"
#include "jage/ui/renderer.hpp"
#include "jage/ui/text_layout.hpp"
#include "jage/ui/glyph_sets.hpp"
#include "jage/ui/world.hpp"
#include "jage/ui/panel_renderer.hpp"
#include "jage/physics/physics.hpp"
#include "jage/scene/transform.hpp"

namespace jage::scripting::bindings::ui_faults {
namespace {
std::atomic<bool> g_held{false};
std::atomic<std::uint32_t> g_delay_ms{0};
}  // namespace
void hold_image_decodes(bool on) noexcept { g_held.store(on, std::memory_order_release); }
bool image_decodes_held() noexcept { return g_held.load(std::memory_order_acquire); }
void delay_image_decodes(std::uint32_t ms) noexcept { g_delay_ms.store(ms, std::memory_order_release); }
std::uint32_t image_decode_delay() noexcept { return g_delay_ms.load(std::memory_order_acquire); }
}  // namespace jage::scripting::bindings::ui_faults

namespace jage::scripting::bindings {
void hold_ui_image_decodes(bool on) noexcept { ui_faults::hold_image_decodes(on); }
struct UiCanvases {
    rhi::Device* device = nullptr;
    rhi::Format screen = rhi::Format::Unknown;
    std::unique_ptr<ui::CanvasRenderer> canvas, hdr;
};
struct ProjectTexts {
    struct Font {
        std::string family, path, error;
        std::shared_ptr<const assets::Font> font;  // null: it did not read, `error` says why
        core::Sha256 hash;
        bool has_set = false;
        assets::GlyphPageSet set;
    };
    std::string folder;
    std::shared_ptr<const platform::ResolvedRoot> root;
    std::shared_ptr<ui::ProjectGlyphSets> sets;
    std::vector<Font> fonts;
    float font_size = 32;
    detail::LocSources terms;
    std::shared_ptr<const assets::Manifest> shader_manifest;
    std::shared_ptr<const renderer::ProjectShaders> shaders;
    std::atomic<bool> read{false};
};
}  // namespace jage::scripting::bindings

namespace jage::scripting::bindings::detail {
bool ensure_device_textures();
bool ensure_hdr_canvas();
bool ensure_screen_canvas(rhi::Format format);

namespace {

constexpr std::string_view kTexturePrefix = "jage-texture:";
constexpr std::string_view kAssetPrefix = "asset:";

// Image sources: jage-texture:<id> (a runtime, render or asset texture) and asset:<path below the assets> (a stylesheet's url); an
// asset's size comes from its record, its pixels from a decode on a background job or, on a fixed clock, inline (manual 13, "Images").
class TextureImages final : public ui::ImageProvider {
public:
    bool resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels* pixels) override {
        return resolve_image(source, out, pixels, nullptr);
    }
    bool resolve_image(std::string_view source, ui::TextureRef& out, ui::ImagePixels* pixels, std::uint64_t* unbound) {
        if (source.starts_with(ui::kSpriteSource)) {
            return sprite(source, sprite_) && resolve_image(sprite_.texture, out, pixels, unbound);
        }
        sync_stamp();
        std::uint64_t key = 0;
        std::uint32_t rw = 0, rh = 0;
        bool sized = false;
        if (source.starts_with(kTexturePrefix)) {
            const std::string_view digits = source.substr(kTexturePrefix.size());
            std::uint64_t id = 0;
            (void)std::from_chars(digits.data(), digits.data() + digits.size(), id, 16);
            std::uint32_t w = 0, h = 0;
            // a render texture draws as it is on the GPU, no pixels come back
            if (resolve_render_texture(id, {}, nullptr, out, pixels, unbound)) return true;
            if (texture_rgba8(id, w, h, pixels != nullptr ? &pixels->rgba : nullptr)) {
                out.key = id;
                out.width = w;
                out.height = h;
                if (pixels != nullptr) { pixels->width = w; pixels->height = h; }
                return true;
            }
            key = id;
            sized = record_size(key, [&] { return asset_image_size_by_id(id, rw, rh); }, rw, rh);
            if (sized && pixels == nullptr && !files_.contains(key)) return sized_ref(key, rw, rh, out);
            if (!start(key, [&](std::vector<std::string>& files, std::string& label, std::string& relative) {
                    relative.clear();
                    return asset_files_by_id(id, files, &label);
                })) return false;
        } else if (source.starts_with(kAssetPrefix)) {
            const std::string_view rel = source.substr(kAssetPrefix.size());
            const AssetSource& asset = asset_source(rel);
            const std::string& canonical = asset.canonical;
            key = asset.key;
            if (asset.refused) {
                if (missing_.contains(key)) return false;
                std::vector<std::uint8_t> ignored;
                (void)asset_read_by_path(rel, ignored, nullptr);
                missing_.insert(key);
                return false;
            }
            if (asset.render_texture) {
                auto [it, inserted] = render_assets_.try_emplace(key);
                if (inserted) {
                    std::uint64_t aid = 0;
                    std::uint32_t w = 0, h = 0;
                    if (asset_id_of_path(canonical, aid) && render_texture_declared(aid, w, h)) {
                        it->second.id = aid;
                    } else {
                        it->second.missing = true;
                        core::emit(core::Severity::Warning, "script-ui", canonical + ": no such render texture asset");
                    }
                }
                if (it->second.missing) return false;
                return resolve_render_texture(it->second.id, canonical, &it->second, out, pixels, unbound);
            }
            sized = record_size(key, [&] { return asset_image_size_by_path(canonical, rw, rh); }, rw, rh);
            if (sized && pixels == nullptr && !files_.contains(key)) return sized_ref(key, rw, rh, out);
            if (!start(key, [&](std::vector<std::string>& files, std::string& label, std::string& relative) {
                    relative = canonical;
                    return asset_files_by_path(canonical, files, &label);
                })) return false;
        } else if (std::span<const std::uint8_t> png; ui::engine_logo_png(source, png, rw, rh)) {
            key = core::fnv1a64(source) | (1ull << 62);
            sized = true;
            if (pixels == nullptr && !files_.contains(key)) return sized_ref(key, rw, rh, out);
            if (!start(key, [&](std::vector<std::string>&, std::string& label, std::string&) { label = std::string(source); return true; }, png)) return false;
        } else {
            return false;
        }
        const Decoded* d = finished(key);
        if (d == nullptr && !sized) {  // no size in its record: measured once its decode finished
            out.key = decodes_.contains(key) ? key : 0;
            return false;
        }
        out.key = key;
        out.width = d != nullptr ? d->width : rw;
        out.height = d != nullptr ? d->height : rh;
        if (pixels != nullptr) {
            pixels->width = out.width;
            pixels->height = out.height;
            pixels->rgba.clear();
            if (d != nullptr) pixels->rgba = d->rgba;
        }
        return true;
    }
    // a sprite of the project (sprite:<path>#<name>, a Single texture's path, a sprite's id) or one Sprite.Create made (its id)
    bool sprite(std::string_view source, ui::SpriteImage& out) override {
        if (!source.starts_with(ui::kSpriteSource)) return false;
        sync_stamp();
        const std::string_view spec = source.substr(ui::kSpriteSource.size());
        // only project sprites are kept: a runtime sprite is read each time, its texture's size as it is now (0 once gone)
        if (const auto it = sprites_.find(spec); it != sprites_.end()) { out = it->second; return true; }
        JageSpriteInfo info{};
        if (!ui_sprite(spec, info, out.texture) || info.height > info.texture_height || info.y > info.texture_height - info.height) {
            if (!sprite_warned_.contains(spec)) {
                sprite_warned_.emplace(spec);
                core::emit(core::Severity::Warning, "script-ui", "image " + std::string(source) + " names no sprite of the project and no live runtime sprite: it draws nothing");
            }
            return false;
        }
        if (const auto warned = sprite_warned_.find(spec); warned != sprite_warned_.end()) sprite_warned_.erase(warned);
        out.x = info.x;
        out.y = info.texture_height - info.y - info.height;
        out.width = info.width;
        out.height = info.height;
        out.border[0] = static_cast<float>(info.border_left); out.border[1] = static_cast<float>(info.border_bottom);
        out.border[2] = static_cast<float>(info.border_right); out.border[3] = static_cast<float>(info.border_top);
        if (info.runtime == 0) sprites_.insert_or_assign(std::string(spec), out);
        return true;
    }
    // the version an upload is current for: a runtime texture's, else the decode's number
    [[nodiscard]] std::uint64_t version(std::uint64_t key) const noexcept { const auto it = files_.find(key); return it != files_.end() ? it->second.serial : texture_version(key); }
    bool reimported(std::uint64_t key) { sync_stamp(); return changed_.contains(key); }
    // Decodes run inline (a fixed clock, a picture): the result is there when resolve returns.
    void set_inline(bool on) noexcept { inline_ = on; }
    [[nodiscard]] bool decoding(std::uint64_t key) const noexcept { return decodes_.contains(key); }
    [[nodiscard]] std::size_t decodes_in_flight() const noexcept { return decodes_.size(); }
    [[nodiscard]] std::uint64_t decoded_on_frame() const noexcept { return decoded_on_frame_; }
    [[nodiscard]] std::uint64_t decoded_off_frame() const noexcept { return decoded_off_frame_; }
    void decoding_keys(std::vector<std::uint64_t>& out) const {
        for (const auto& [key, job] : decodes_) out.push_back(key);
    }
    [[nodiscard]] std::uint64_t decodes_started() const noexcept { return decodes_started_; }
    // True while the decode of `key` runs or is held; a finished one goes into the decoded images.
    bool running(std::uint64_t key) {
        const auto it = decodes_.find(key);
        if (it == decodes_.end()) return false;
        (void)finished(key);
        return decodes_.contains(key);
    }
    // The keys whose decode arrived after a layout measured them without a size from their record, since the last call.
    void take_arrived_unsized(std::vector<std::uint64_t>& out) {
        out.swap(arrived_unsized_);
        arrived_unsized_.clear();
    }
    // Drops the decode of `key`; a running job ends on its own.
    void drop(std::uint64_t key) { decodes_.erase(key); }
    void reset() {
        sprites_.clear();
        sprite_warned_.clear();
        render_assets_.clear();
        asset_sources_.clear();
        files_.clear();
        contents_.clear();
        changed_.clear();
        missing_.clear();
        warned_.clear();
        sizes_.clear();
        decodes_.clear();  // a running job keeps its own share of the decode
        arrived_unsized_.clear();
        stamp_ = {};
    }

private:
    // An asset: source read once until the assets change: its key and its file's canonical name, or refused
    struct AssetSource { std::uint64_t key = 0; std::string canonical; bool refused = false, render_texture = false; };
    const AssetSource& asset_source(std::string_view relative) {
        if (const auto it = asset_sources_.find(relative); it != asset_sources_.end()) return it->second;
        AssetSource s;
        s.refused = !asset_canonical_relative(relative, s.canonical);
        s.key = s.refused ? core::fnv1a64(relative) | (1ull << 62) : core::fnv1a64(s.canonical) | (1ull << 63);
        s.render_texture = !s.refused && s.canonical.ends_with(".rendertexture.json");
        return asset_sources_.emplace(std::string(relative), std::move(s)).first->second;
    }
    std::map<std::string, AssetSource, std::less<>> asset_sources_;
    struct RenderTextureAsset { std::uint64_t id = 0; bool missing = false; bool warned_unbound = false; };
    bool resolve_render_texture(std::uint64_t id, std::string_view asset_path, RenderTextureAsset* slot, ui::TextureRef& out, ui::ImagePixels* pixels, std::uint64_t* unbound) {
        std::uint32_t w = 0, h = 0;
        if (!render_texture_declared(id, w, h)) return false;
        const bool live = render_texture_handle(id).valid();
        if (!live && unbound != nullptr) *unbound = id;
        out.key = live ? id : 0;
        out.width = w;
        out.height = h;
        if (live) {
            if (slot != nullptr) slot->warned_unbound = false;
        } else if (host().renderer != nullptr && slot != nullptr && !slot->warned_unbound) {
            slot->warned_unbound = true;
            core::emit(core::Severity::Warning, "script-ui", std::string(asset_path) + ": render texture is not bound");
        }
        if (pixels != nullptr) { pixels->width = w; pixels->height = h; }
        return true;
    }
    std::unordered_map<std::uint64_t, RenderTextureAsset> render_assets_;
    std::map<std::string, ui::SpriteImage, std::less<>> sprites_;  // project sprites by spec, until the assets change
    ui::SpriteImage sprite_;                                        // the sprite resolve looks at: its string keeps its capacity
    std::set<std::string, std::less<>> sprite_warned_;              // specs that named no sprite: warned once until one resolves
    struct Decoded { std::uint64_t serial = 0; std::uint32_t width = 0, height = 0; std::vector<std::uint8_t> rgba; };
    struct Decode {
        std::vector<std::string> files;
        std::string label, relative;
        std::span<const std::uint8_t> embedded;  // the bytes themselves instead of files
        Decoded image;
        std::string error;
        bool read = false, ok = false, held = false;
        bool unlisted = false;  // the asset database has no record of it yet: its bytes give the hash
        core::Sha256 hash;
        std::atomic<bool> done{false};
    };
    // `listed`: the asset database has its record. Before that the file is known by its path below assets/, or by the id alone.
    struct Content { bool listed = false; std::uint64_t asset = 0; std::string path; core::Sha256 hash; };
    static bool vector_file(std::string_view path) { const std::string_view ext = platform::extension(path); return ext == ".svg" || ext == ".SVG"; }
    // A vector drawing at one pixel per unit of its viewBox.
    static bool rasterise(std::span<const std::uint8_t> file, assets::Image& out, std::string& error) {
        assets::VectorDocument drawing;
        if (!assets::parse_svg({reinterpret_cast<const char*>(file.data()), file.size()}, drawing, error)) return false;
        const auto side = [](float units) { return core::saturate_cast<std::uint32_t>(std::ceil(std::clamp(units, 1.0f, 4096.0f))); };
        out = assets::rasterize_vector(drawing, side(drawing.width), side(drawing.height));
        return !out.pixels.empty();
    }
    static void run(Decode& job) {
        if (const std::uint32_t ms = ui_faults::image_decode_delay(); ms != 0) std::this_thread::sleep_for(std::chrono::milliseconds(ms));
        std::vector<std::uint8_t> bytes;
        bool vector = false;
        for (const std::string& f : job.files) if ((job.read = platform::read_file(f, bytes))) { vector = vector_file(f); break; }
        if (job.unlisted && job.read) job.hash = core::sha256(bytes);
        assets::Image img;
        if (vector ? rasterise(bytes, img, job.error)
                   : (job.read || !job.embedded.empty()) && assets::decode_image_rgba8(job.embedded.empty() ? std::span<const std::uint8_t>(bytes) : job.embedded, img, job.error)) {
            ui::append_image_mips(img.width, img.height, img.pixels);  // the chain off the frame: set_image uploads it as it is
            job.image.width = img.width;
            job.image.height = img.height;
            job.image.rgba = std::move(img.pixels);
            job.ok = true;
        }
        job.done.store(true, std::memory_order_release);
    }
    void sync_stamp() {
        const AssetStamp now = asset_stamp();
        if (now != stamp_) {
            missing_.clear();
            sizes_.clear();
            sprites_.clear();
            render_assets_.clear();
            asset_sources_.clear();
            stamp_ = now;
            note_changed();
        }
    }
    // A picture whose file changed is decoded again; what it drew before draws until then. One whose file is gone goes.
    void note_changed() {
        if (stamp_.db == nullptr) return;
        std::erase_if(contents_, [this](auto& known) { return !still_named(known.first, known.second); });
    }
    // Marks `key` when its record has other content than was decoded; false: its record is gone, and the picture with it.
    bool still_named(std::uint64_t key, Content& content) {
        const auto record = !content.listed && !content.path.empty() ? stamp_.db->find_path(content.path) : stamp_.db->find(assets::AssetId{content.asset});
        if (record == nullptr && content.listed) {
            decodes_.erase(key);
            files_.erase(key);
            changed_.erase(key);
            return false;
        }
        if (record == nullptr || record->content_hash == core::Sha256{}) return true;  // the walk of the folder has not come to it
        content.listed = true;
        content.asset = record->id.value;
        if (record->content_hash == content.hash) return true;
        decodes_.erase(key);
        content.hash = record->content_hash;
        changed_.insert(key);
        return true;
    }
    // a measure of an imported image: its record's size, its file not read and not decoded
    static bool sized_ref(std::uint64_t key, std::uint32_t w, std::uint32_t h, ui::TextureRef& out) {
        out.key = key;
        out.width = w;
        out.height = h;
        return true;
    }
    template <class SizeFn>
    bool record_size(std::uint64_t key, SizeFn&& read, std::uint32_t& w, std::uint32_t& h) {
        if (const auto it = sizes_.find(key); it != sizes_.end()) { w = it->second.first; h = it->second.second; return w != 0; }
        if (!read()) { w = h = 0; }
        sizes_[key] = {w, h};
        return w != 0;
    }
    // The decode of `key` is done, running or started now (inline: done); false: the image does not load.
    template <class LocateFn>
    bool start(std::uint64_t key, LocateFn&& locate, std::span<const std::uint8_t> embedded = {}) {
        if (const auto at_work = decodes_.find(key); at_work != decodes_.end()) {
            // a picture does not wait for the job: it decodes for itself
            if (!inline_ || at_work->second->held || at_work->second->done.load(std::memory_order_acquire)) return true;
            decodes_.erase(at_work);
        } else if (files_.contains(key) && !changed_.contains(key)) {
            return true;
        }
        if (missing_.contains(key)) return false;
        auto job = std::make_shared<Decode>();
        job->embedded = embedded;
        if (!locate(job->files, job->label, job->relative)) {
            missing_.insert(key);
            if (!job->label.empty() && warned_.insert(key).second) core::emit(core::Severity::Warning, "script-ui", "image " + job->label + " did not load");
            return false;
        }
        if (stamp_.db != nullptr && embedded.empty()) {
            const auto record = job->relative.empty() ? stamp_.db->find(assets::AssetId{key}) : stamp_.db->find_path(job->relative);
            if (record != nullptr && record->content_hash != core::Sha256{}) contents_[key] = {true, record->id.value, {}, record->content_hash};
            else job->unlisted = true;
        }
        ++decodes_started_;
        if (ui_faults::image_decodes_held()) {
            job->held = true;
            decodes_[key] = job;
            return true;
        }
        if (inline_ || !jobs::started()) {
            run(*job);
            ++decoded_on_frame_;
            return take(key, *job, false);
        }
        decodes_[key] = job;
        jobs::JobDesc jd;
        jd.name = "ui-image-decode";
        jd.subsystem = "script-ui";
        jd.background = true;
        jd.fn = [job] { run(*job); };
        jobs::run(std::move(jd));
        return true;
    }
    // A finished decode into the decoded images, or into the missing ones with its warning.
    bool take(std::uint64_t key, Decode& job, bool arrived) {
        changed_.erase(key);
        if (!job.ok) {
            files_.erase(key);
            missing_.insert(key);
            if (warned_.insert(key).second) core::emit(core::Severity::Warning, "script-ui", "image " + job.label + " did not load" + (job.error.empty() ? std::string() : ": " + job.error));
            return false;
        }
        if (!job.relative.empty()) asset_read_succeeded(job.relative);
        if (job.unlisted && job.read && stamp_.db != nullptr) (void)still_named(key, contents_[key] = {false, key, job.relative, job.hash});  // it may be listed since
        missing_.erase(key);
        warned_.erase(key);
        job.image.serial = ++serial_;
        Decoded& held = files_[key];
        const bool resized = held.serial != 0 && (held.width != job.image.width || held.height != job.image.height);
        held = std::move(job.image);
        if (const auto it = sizes_.find(key); resized || (arrived && (it == sizes_.end() || it->second.first == 0))) arrived_unsized_.push_back(key);
        return true;
    }
    const Decoded* finished(std::uint64_t key) {
        const auto it = files_.find(key);
        const Decoded* const before = it != files_.end() ? &it->second : nullptr;  // drawn until its file's new content is decoded
        const auto d = decodes_.find(key);
        if (d != decodes_.end() && d->second->held && !ui_faults::image_decodes_held()) {
            d->second->held = false;
            run(*d->second);  // a held decode released: it runs here
            ++decoded_on_frame_;
            --decoded_off_frame_;
        }
        if (d == decodes_.end() || !d->second->done.load(std::memory_order_acquire)) return before;
        const std::shared_ptr<Decode> job = std::move(d->second);
        decodes_.erase(d);
        ++decoded_off_frame_;
        if (!take(key, *job, true)) return nullptr;
        return &files_[key];
    }
    std::unordered_map<std::uint64_t, Content> contents_;  // of the project's pictures decoded so far
    std::unordered_set<std::uint64_t> changed_;            // of them, those to decode again
    std::uint64_t serial_ = 0;
    std::unordered_map<std::uint64_t, Decoded> files_;
    std::unordered_map<std::uint64_t, std::shared_ptr<Decode>> decodes_;
    std::unordered_map<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>> sizes_;  // from the records: 0 x 0 when a record has none
    std::unordered_set<std::uint64_t> missing_;
    std::unordered_set<std::uint64_t> warned_;
    std::vector<std::uint64_t> arrived_unsized_;
    AssetStamp stamp_{};
    bool inline_ = false;
    std::uint64_t decoded_on_frame_ = 0, decoded_off_frame_ = 0, decodes_started_ = 0;
};

bool component_field_path(const schema::Type& root, std::string_view path, bool& read_only) {
    const schema::Type* owner = &root;
    const schema::Field* indexed = nullptr;
    read_only = false;
    for (std::size_t at = 0; at <= path.size();) {
        const std::size_t dot = path.find('.', at);
        const std::string_view part = path.substr(at, dot == std::string_view::npos ? path.size() - at : dot - at);
        if (part.empty()) return false;
        const bool last = dot == std::string_view::npos;
        if (indexed != nullptr) {
            std::size_t index = 0;
            const auto parsed = std::from_chars(part.data(), part.data() + part.size(), index);
            if (parsed.ec != std::errc() || parsed.ptr != part.data() + part.size()) return false;
            if (indexed->kind != schema::Kind::Buffer && index >= indexed->count) return false;
            if (last) return true;
            const bool nested = indexed->kind == schema::Kind::Struct ||
                                (indexed->kind == schema::Kind::Buffer && indexed->element == schema::Kind::Struct);
            if (!nested || (owner = schema::find_type(indexed->type)) == nullptr) return false;
            indexed = nullptr;
        } else {
            const auto it = std::find_if(owner->fields.begin(), owner->fields.end(),
                                         [&](const schema::Field& field) { return field.name == part; });
            if (it == owner->fields.end()) return false;
            read_only = read_only || it->read_only;
            if (last) return true;
            if (it->kind == schema::Kind::Buffer || it->count > 1) {
                indexed = &*it;
            } else if (it->kind == schema::Kind::Struct) {
                owner = schema::find_type(it->type);
                if (owner == nullptr) return false;
            } else {
                return false;
            }
        }
        at = dot + 1;
    }
    return false;
}

struct ComponentScratch {
    const schema::Type* type = nullptr;
    void* storage = nullptr;
    std::size_t align = alignof(std::max_align_t);
    ComponentScratch(const schema::Type& schema, const void* source) : type(&schema) {
        align = std::max<std::size_t>(schema.align, alignof(std::max_align_t));
        storage = ::operator new(schema.size, std::align_val_t(align), std::nothrow);
        if (storage == nullptr) return;
        if (schema.copy != nullptr) schema.copy(storage, source);
        else std::memcpy(storage, source, schema.size);
    }
    ~ComponentScratch() {
        if (storage != nullptr && type->destroy != nullptr) type->destroy(storage);
        ::operator delete(storage, std::align_val_t(align));
    }
    ComponentScratch(const ComponentScratch&) = delete;
    ComponentScratch& operator=(const ComponentScratch&) = delete;
    [[nodiscard]] void* data() noexcept { return storage; }
    [[nodiscard]] const void* data() const noexcept { return storage; }
    [[nodiscard]] bool valid() const noexcept { return storage != nullptr; }
};

void copy_scalar(schema::Kind kind, std::uint64_t type, std::size_t size, void* destination, const void* source) {
    if (kind != schema::Kind::Struct) {
        std::memcpy(destination, source, size);
        return;
    }
    const schema::Type* nested = schema::find_type(type);
    if (nested == nullptr || nested->trivial) {
        std::memcpy(destination, source, size);
        return;
    }
    nested->destroy(destination);
    nested->copy(destination, source);
}

bool copy_field(const schema::Field& field, void* destination, const void* source) {
    if (field.kind == schema::Kind::Buffer) {
        const std::size_t size = field.buffer_size(source);
        field.buffer_resize(destination, size);
        if (size != 0) std::memcpy(field.buffer_data(destination), field.buffer_data(const_cast<void*>(source)), size * field.element_size);
        return true;
    }
    if (field.count == 1) {
        copy_scalar(field.kind, field.type, field.size, destination, source);
        return true;
    }
    if (field.kind != schema::Kind::Struct) {
        std::memcpy(destination, source, static_cast<std::size_t>(field.size) * field.count);
        return true;
    }
    for (std::uint32_t i = 0; i < field.count; ++i) {
        copy_scalar(field.kind, field.type, field.size, static_cast<char*>(destination) + i * field.size,
                    static_cast<const char*>(source) + i * field.size);
    }
    return true;
}

bool copy_component_field(const schema::Type& root, std::string_view path, void* destination, const void* source) {
    const schema::Type* owner = &root;
    void* destination_base = destination;
    const void* source_base = source;
    std::size_t at = 0;
    while (at <= path.size()) {
        const std::size_t dot = path.find('.', at);
        const std::string_view part = path.substr(at, dot == std::string_view::npos ? path.size() - at : dot - at);
        const auto found = std::find_if(owner->fields.begin(), owner->fields.end(),
                                        [&](const schema::Field& field) { return field.name == part; });
        if (found == owner->fields.end()) return false;
        void* destination_field = static_cast<char*>(destination_base) + found->offset;
        const void* source_field = static_cast<const char*>(source_base) + found->offset;
        if (dot == std::string_view::npos) return copy_field(*found, destination_field, source_field);
        at = dot + 1;
        if (found->kind == schema::Kind::Buffer || found->count > 1) {
            const std::size_t index_end = path.find('.', at);
            const std::string_view index_text = path.substr(at, index_end == std::string_view::npos ? path.size() - at : index_end - at);
            std::size_t index = 0;
            const auto parsed = std::from_chars(index_text.data(), index_text.data() + index_text.size(), index);
            if (parsed.ec != std::errc() || parsed.ptr != index_text.data() + index_text.size()) return false;
            const std::size_t count = found->kind == schema::Kind::Buffer ? found->buffer_size(source_field) : found->count;
            if (index >= count) return false;
            const schema::Kind element_kind = found->kind == schema::Kind::Buffer ? found->element : found->kind;
            const std::size_t element_size = found->kind == schema::Kind::Buffer ? found->element_size : found->size;
            if (found->kind == schema::Kind::Buffer) {
                if (index >= found->buffer_size(destination_field)) return false;
                destination_base = static_cast<char*>(found->buffer_data(destination_field)) + index * element_size;
                source_base = static_cast<const char*>(found->buffer_data(const_cast<void*>(source_field))) + index * element_size;
            } else {
                destination_base = static_cast<char*>(destination_field) + index * element_size;
                source_base = static_cast<const char*>(source_field) + index * element_size;
            }
            if (index_end == std::string_view::npos)
                return (copy_scalar(element_kind, found->type, element_size, destination_base, source_base), true);
            if (element_kind != schema::Kind::Struct || (owner = schema::find_type(found->type)) == nullptr) return false;
            at = index_end + 1;
            continue;
        }
        if (found->kind != schema::Kind::Struct || (owner = schema::find_type(found->type)) == nullptr) return false;
        destination_base = destination_field;
        source_base = source_field;
    }
    return false;
}

class DocumentSource final : public ui::DataSource {
public:
    DocumentSource(std::uint64_t document, std::shared_ptr<ui::JsonSource> json)
        : document_(document), json_(std::move(json)), json_version_(json_->version()) {}

    [[nodiscard]] bool get(std::string_view path, core::json::Value& out) const override {
        Binding* binding = find(path);
        if (binding == nullptr) return json_->get(path, out);
        if (step_active(*binding)) {
            if (!binding->has_cached) return false;
            out = binding->cached;
            return true;
        }
        if (!live(*binding)) return false;
        const core::json::Value component = schema::to_json(*binding->schema, binding->world->get_read(binding->entity, binding->component));
        const core::json::Value* field = ui::json_walk(component, binding->field);
        if (field == nullptr) return false;
        binding->cached = *field;
        binding->has_cached = true;
        binding->world->arm_writes();
        out = binding->cached;
        return true;
    }

    [[nodiscard]] bool set(std::string_view path, const core::json::Value& value) override {
        Binding* binding = find(path);
        if (binding == nullptr) return json_->set(path, value);
        if (step_active(*binding)) {
            step_error(path, "write");
            return false;
        }
        if (!binding->writable) return write_warning(*binding, "the schema field is read-only");
        if (!live(*binding)) return write_warning(*binding, "the entity component is not live");
        const void* current = binding->world->get_read(binding->entity, binding->component);
        core::json::Value candidate = schema::to_json(*binding->schema, current);
        core::json::Value* field = ui::json_walk(candidate, binding->field, false);
        if (field == nullptr) return write_warning(*binding, "the schema field does not resolve");
        *field = value;
        (void)schema::stamp_field_version(*binding->schema, binding->field, *field);
        ComponentScratch parsed(*binding->schema, current);
        ComponentScratch updated(*binding->schema, current);
        if (!parsed.valid() || !updated.valid()) return write_warning(*binding, "the component scratch allocation failed");
        std::vector<schema::Issue> issues;
        if (!schema::from_json(*binding->schema, candidate, parsed.data(), issues)) {
            if (!binding->warned_issue) {
                binding->warned_issue = true;
                const std::string reason = issues.empty() ? "schema validation failed" : issues.front().field + ": " + issues.front().message;
                (void)write_warning(*binding, reason);
            }
            return false;
        }
        if (!copy_component_field(*binding->schema, binding->field, updated.data(), parsed.data()))
            return write_warning(*binding, "the schema field could not be copied");
        const core::json::Value normalized = schema::to_json(*binding->schema, updated.data());
        if (core::json::write(normalized) == core::json::write(schema::to_json(*binding->schema, current))) return true;
        if (!binding->schema->presentation) {
            binding->world->commands().set(binding->entity, binding->component, updated.data(), binding->schema->size);
            if (const core::json::Value* normalized_field = ui::json_walk(normalized, binding->field); normalized_field != nullptr) {
                binding->cached = *normalized_field;
                binding->has_cached = true;
            }
            return true;
        }
        void* destination = binding->world->get(binding->entity, binding->component);
        if (destination == nullptr) return write_warning(*binding, "the entity component is not live");
        if (binding->schema->trivial) std::memcpy(destination, updated.data(), binding->schema->size);
        else { binding->schema->destroy(destination); binding->schema->copy(destination, updated.data()); }
        binding->observed = state_of(*binding);
        binding->world->arm_writes();
        if (const core::json::Value* normalized_field = ui::json_walk(normalized, binding->field); normalized_field != nullptr) {
            binding->cached = *normalized_field;
            binding->has_cached = true;
        }
        changed();
        return true;
    }

    [[nodiscard]] std::uint64_t version() const noexcept override {
        JAGE_PROFILE_ZONE("ui.component_binding.version", "script-ui");
        bool moved = false;
        if (const std::uint64_t now = json_->version(); now != json_version_) {
            json_version_ = now;
            moved = true;
        }
        for (Binding& binding : bindings_) {
            if (step_active(binding)) continue;
            const ComponentState now = state_of(binding);
            if (binding.world != nullptr && binding.world->id() == binding.world_id) binding.world->arm_writes();
            if (now == binding.observed) continue;
            binding.observed = now;
            moved = true;
        }
        if (moved) changed();
        return version_;
    }

    [[nodiscard]] bool bind(std::string_view path, ecs::World& world, ecs::Entity entity, ecs::TypeId component,
                            std::string_view field, bool writable) {
        if (world.in_step() || core::thread_step_depth() != 0) {
            step_error(path, "bind");
            return false;
        }
        const schema::Type* type = schema::find_type(component);
        bool read_only = false;
        if (path.empty()) return bind_warning(path, "the document path is empty");
        if (field.empty()) return bind_warning(path, "the schema field path is empty");
        if (type == nullptr || !type->is_component) return bind_warning(path, "the component schema is not registered");
        if (!world.alive(entity)) return bind_warning(path, "the entity is not alive");
        if (world.get_read(entity, component) == nullptr) return bind_warning(path, "the entity does not have the component");
        if (!component_field_path(*type, field, read_only)) return bind_warning(path, "schema field '" + std::string(field) + "' does not exist");
        if (writable && read_only) return bind_warning(path, "schema field '" + std::string(field) + "' is read-only");
        const core::json::Value value = schema::to_json(*type, world.get_read(entity, component));
        const core::json::Value* initial = ui::json_walk(value, field);
        if (initial == nullptr) return bind_warning(path, "schema field '" + std::string(field) + "' does not resolve");
        keep_world(world);
        Binding made{std::string(path), std::string(field), &world, world.id(), entity, component, type, writable, {}, *initial, true, false};
        made.observed = state_of(made);
        world.arm_writes();
        if (Binding* existing = find(path)) *existing = std::move(made);
        else bindings_.push_back(std::move(made));
        changed();
        return true;
    }

    [[nodiscard]] bool unbind(std::string_view path) {
        const std::size_t before = bindings_.size();
        std::erase_if(bindings_, [&](const Binding& binding) { return binding.path == path; });
        if (bindings_.size() == before) return false;
        changed();
        return true;
    }

    void world_destroyed(ecs::World& world) noexcept {
        bool moved = false;
        for (Binding& binding : bindings_) {
            if (binding.world != &world || binding.world_id != world.id()) continue;
            binding.world = nullptr;
            binding.observed = {};
            moved = true;
        }
        if (moved) changed();
    }

private:
    struct ComponentState {
        std::uint64_t structure = 0, restores = 0, writes = 0;
        std::uint32_t version = 0;
        std::uint8_t status = 0;
        friend bool operator==(const ComponentState&, const ComponentState&) = default;
    };
    struct Binding {
        std::string path, field;
        ecs::World* world = nullptr;
        std::uint64_t world_id = 0;
        ecs::Entity entity{};
        ecs::TypeId component = 0;
        const schema::Type* schema = nullptr;
        bool writable = false;
        mutable ComponentState observed{};
        mutable core::json::Value cached;
        mutable bool has_cached = false;
        bool warned_issue = false;
    };

    [[nodiscard]] static bool step_active(const Binding& binding) noexcept {
        return core::thread_step_depth() != 0 ||
               (binding.world != nullptr && binding.world->id() == binding.world_id && binding.world->in_step());
    }
    [[nodiscard]] static bool live(const Binding& binding) noexcept {
        return binding.world != nullptr && binding.world->id() == binding.world_id && binding.world->alive(binding.entity) &&
               binding.world->has(binding.entity, binding.component);
    }
    [[nodiscard]] static ComponentState state_of(const Binding& binding) noexcept {
        if (binding.world == nullptr || binding.world->id() != binding.world_id) return {};
        ComponentState snapshot{binding.world->structure(), binding.world->restores(), binding.world->writes(binding.component), 0, 0};
        if (!binding.world->alive(binding.entity)) return snapshot;
        snapshot.status = 1;
        if (!binding.world->has(binding.entity, binding.component)) return snapshot;
        snapshot.status = 2;
        snapshot.version = binding.world->change_version(binding.entity, binding.component);
        return snapshot;
    }
    [[nodiscard]] Binding* find(std::string_view path) const {
        const auto it = std::find_if(bindings_.begin(), bindings_.end(), [&](const Binding& binding) { return binding.path == path; });
        return it != bindings_.end() ? &*it : nullptr;
    }
    [[nodiscard]] bool bind_warning(std::string_view path, std::string reason) const {
        core::emit(core::Severity::Warning, "ui", "document " + std::to_string(document_) + " binding '" + std::string(path) + "' refused: " + std::move(reason));
        return false;
    }
    [[nodiscard]] bool write_warning(const Binding& binding, std::string reason) const {
        core::emit(core::Severity::Warning, "ui", "document " + std::to_string(document_) + " binding '" + binding.path + "' write refused: " + std::move(reason));
        return false;
    }
    void step_error(std::string_view path, std::string_view operation) const {
        core::emit(core::Severity::Error, "ui", "document " + std::to_string(document_) + " binding '" + std::string(path) +
                                                "' cannot " + std::string(operation) + " during a simulation step");
    }
    void changed() const noexcept { if (++version_ == 0) ++version_; }

    std::uint64_t document_ = 0;
    std::shared_ptr<ui::JsonSource> json_;
    mutable std::vector<Binding> bindings_;
    mutable std::uint64_t json_version_ = 0;
    mutable std::uint64_t version_ = 1;
};

struct Slot {
    ui::Element* element = nullptr;
    ui::ElementPtr owned;  // a detached element the handle keeps
    void* user = nullptr;
    std::uint32_t generation = 1;
    std::uint32_t mask = 0, trickle_mask = 0;
};

constexpr float kNoPointer = -1.0e9f;    // the document has not seen the pointer
constexpr float kPointerAway = -2.0e9f;  // it left the panel or the window lost the focus: the next event places it again
constexpr std::uint64_t kEveryDocument = 0;  // a press no document's element took: every screen panel sees its press and end

struct Claim {
    std::size_t event = 0;
    std::uint32_t pointer = 0;
    std::uint64_t doc = kEveryDocument;
};

struct Owner {
    std::uint32_t pointer = 0;
    std::uint64_t doc = kEveryDocument;
    float x = 0, y = 0;  // the last window point routed
    float pressure = 1.0f, radius = 0.0f, tilt_x = 0.0f, tilt_y = 0.0f;
    platform::PointerKind kind = platform::PointerKind::Touch;
    bool eraser = false;
    bool held = false, ending = false, cancelled = false;  // ending: released this input frame, still held for the game's reads
    bool barrel = false, upper = false;
    float turn = 0.0f;
};

struct PanelImage {
    std::uint64_t key = 0, pixels = 0, draw = 0;
    bool uploading = false;
};

struct Doc {
    std::uint64_t id = 0;
    std::uint64_t sequence = 0;  // the tie-break of equal sort orders: its id, scene documents' handed out in entity order
    std::string name;
    std::unique_ptr<ui::Document> doc;
    std::shared_ptr<ui::JsonSource> data;
    std::shared_ptr<DocumentSource> source;
    std::shared_ptr<text::LocalizationManager> loc;  // terms of its own from SetLanguage; null: it follows the project's
    std::uint64_t project_loads = 0;                  // the load of the project's localisation it follows
    std::unique_ptr<ui::Painter> painter;
    JageUiPanel panel{};
    bool changed = true, waiting = false, extra_text_waiting = false;
    std::uint64_t target_revision = 0, painted_faces = 0, glyph_revision = 0, glyph_recorded = 0;
    std::vector<PanelImage> inputs;
    AssetStamp assets{};
    bool resolve_again = false;
    bool update(float dt) {
        const bool repaint = doc->update(dt);
        if (repaint) changed = true;
        return repaint;
    }
    float width = 0, height = 0;  // explicit size, 0: from the target or the screen
    std::uint64_t surface = 0;
    ecs::Entity panel_entity{};
    bool panel_input = false, panel_visible = false, laid_out = false;
    bool passive = false;
    bool measured = false, custom_insets = false, covered = false;
    float last_x = kNoPointer, last_y = kNoPointer;  // where the pointer was last placed, in the layout
    float last_tilt_x = 0.0f, last_tilt_y = 0.0f;
    ui::PointerType last_pointer_type = ui::PointerType::Mouse;
    bool last_eraser = false, last_barrel = false, last_upper = false;
    float last_turn = 0.0f;
    bool pen_hovering = false;
    std::uint32_t mouse_buttons = 0;
    std::map<std::uint64_t, std::uint64_t> uploaded;  // image key, texture version
    bool closed = false;  // destroyed by a handler while its dispatch runs; freed after the frame
};

// What an in-place image key last staged: its runtime texture's pixel version and size.
struct InPlaceCopied {
    std::uint64_t version = 0;
    std::uint32_t width = 0, height = 0;
    friend bool operator==(const InPlaceCopied&, const InPlaceCopied&) = default;
};
// A painted image key: the sweep it was last painted in and the sources that showed it, or a paint handler's mesh.
struct ShownImage {
    std::uint64_t painted_at = 0;
    std::map<std::string, std::uint64_t, std::less<>> sources;  // each with the last frame a paint named it
    bool mesh = false;
};

// A texture's source as an Image names it.
struct TextureSource {
    char text[40];
    explicit TextureSource(std::uint64_t id) noexcept { std::snprintf(text, sizeof text, "%s%016llx", kTexturePrefix.data(), static_cast<unsigned long long>(id)); }
    [[nodiscard]] std::string_view view() const noexcept JAGE_LIFETIMEBOUND { return text; }
};

struct NavigationInput {
    std::array<ui::NavigationHold, 4> arrows{};
    std::array<ui::NavigationHold, platform::kMaxGamepads> pads{};
    std::uint64_t frame = ~std::uint64_t{0};
};

struct ProjectFace { std::size_t face = 0; std::string relative; };  // `relative` empty: of a project bound before
// A project font whose file changed, read on a job
struct ProjectFaceRead {
    std::size_t face = 0;
    core::Sha256 hash;
    std::shared_ptr<assets::Font> font;
    assets::GlyphPageSet pages;
    std::string error;
    bool paged = false, told = false;
    std::atomic<bool> done{false};
};

struct PanelHost {
    std::unique_ptr<ui::PanelView> view, secondary;
    std::unique_ptr<ecs::Query> cameras;
    renderer::ExtractedCamera camera;
    std::uint32_t width = 0, height = 0;
    bool active = false;
};

struct LabelHost {
    std::uint64_t id = 0;
    std::unique_ptr<ecs::Query> query, camera;
    std::unique_ptr<ui::LabelLayer> layer;
};

struct State {
    std::vector<Slot> slots = std::vector<Slot>(1);  // slot 0 is never used: handle 0 means none
    std::set<std::string> released_reported;  // the calls that reported a released handle since the UI service last reset
    ui::Document::WarnedIssues warned_issues = std::make_shared<std::unordered_set<std::string>>();  // a fault of a file is one warning a run
    std::vector<std::uint32_t> free;
    std::unordered_map<const ui::Element*, std::uint32_t> index;
    std::map<std::uint64_t, std::unique_ptr<Doc>> docs;
    std::unordered_map<const ui::Element*, Doc*> roots;
    std::unordered_map<const ui::Document*, Doc*> panels;
    std::map<std::uint64_t, LabelHost> labels;
    std::map<std::uint64_t, PanelHost> surfaces, previews;
    std::uint64_t panel_world = 0, panel_focus = 0;
    std::array<std::uint64_t, 16> hand{};
    std::uint64_t label_world = 0;
    ui::LabelOptions label_options;
    std::uint64_t next_doc = 1;
    std::vector<std::uint64_t> order, frame_order;
    std::vector<Claim> claims;
    std::uint64_t claimed_frame = ~std::uint64_t{0}, routed_frame = ~std::uint64_t{0};
    std::array<Owner, 32> owners{};
    bool focus_visible = true;
    NavigationInput navigation;
    JageUiEventFn dispatch = nullptr;
    unsigned dispatching = 0;                 // handlers on the stack
    std::vector<std::unique_ptr<Doc>> closed;  // documents destroyed by a handler, freed when none runs
    std::shared_ptr<ui::FontSet> fonts;
    ui::TextScratch text_scratch;  // every script document's painter and text call lays text out with it: one font set, one thread
    ui::TextBlock paint_block;     // the block of a handler's painted text
    ui::Rect paint_box;            // the border box of the element whose PAINT handler runs, in canvas units
    bool painting = false;
    bool vector_refused = false;   // a refused path was reported (once in the process)
    assets::VecPathBuilder path;   // the path of ui_paint_vector, its contours kept
    ui::TextStyle text_style;      // the style of a measured or painted text: its strings keep their capacity
    std::unique_ptr<ui::Painter> detached;  // the style of a text whose element is in no document
    std::shared_ptr<ui::ProjectGlyphSets> glyph_sets;   // where the faces' page sets come from (manual 13, "Glyph pages")
    std::string glyph_project;                           // the project folder they are of
    std::uint64_t face_revision = 0;                     // the set's when the documents were last laid out again for a face
    std::shared_ptr<TextureImages> images = std::make_shared<TextureImages>();
    std::map<std::string, ProjectFace> project_fonts;  // the font files ui_project_fonts added, by path
    AssetStamp font_stamp;                             // the assets' when they were last compared with their records
    std::vector<std::shared_ptr<ProjectFaceRead>> font_reads;
    std::shared_ptr<ProjectTexts> texts;  // what a play reads beside its frames, until the fonts have taken it
    bool texts_awaited = false;           // it is still being read
    bool project_fonts_due = false;       // a project was bound, or its database had not listed the folder yet: looked up at the next use or paint
    bool texts_beside = false;            // a window's: no use and no paint reads one, late_project_fonts() names what is due
    std::unordered_map<rhi::Format, std::unique_ptr<ui::CanvasRenderer>> screen_canvases;
    ui::CanvasRenderer* canvas = nullptr;
    std::unique_ptr<ui::CanvasRenderer> canvas_hdr;
    std::shared_ptr<ui::DeviceTextures> textures;            // the device's UI textures, both canvases' and every document's
    bool unbounded_uploads = false;                          // hidden, held and loading frames: every pending upload in the frame
    bool picture_frame = false;                              // a screenshot, photo or recording frame: painted on the fixed path
    std::size_t texts_painted = 0, texts_waiting = 0, text_glyphs = 0;  // the screen's last paint: text elements, those waiting, glyph quads drawn
    std::unordered_map<std::uint64_t, InPlaceCopied> copied;  // in-place keys: the pixel version and size staged, over every document
    ui::ImageCopyLimits copy_limits;                          // the profile's, given to every device's UI textures
    float font_size = 32;
    std::map<rhi::Device*, std::weak_ptr<ui::DeviceTextures>> page_sets;
    ui::SystemFontOptions system_font;                        // the profile's, given to the set's platform font
    std::vector<std::uint64_t> painted_images;               // the image keys the frame's paints drew, one for each element that shows one
    std::unordered_map<std::uint64_t, ShownImage> shown_images;  // the image keys painted in the last frame or with a decode or upload pending
    std::uint64_t arrival_relayouts = 0;                         // Image elements laid out again because their unsized image arrived
    std::unordered_map<std::uint64_t, std::string> image_names;  // the element that last showed each image key, for a report
    std::uint64_t sweeps = 0;
    std::set<std::uint64_t> reported_pending;                // fixed clock: the keys already reported pending at a paint
    rhi::Device* canvas_device = nullptr;
    std::shared_ptr<UiCanvases> made_canvases;                // made off the frame, for the device's first canvas
    std::vector<ui::DrawList> screen;  // the screen panels painted by ui_prepare_screen, drawn by ui_draw_screen
    std::vector<std::array<std::uint32_t, 2>> screen_sizes;
    std::vector<std::uint64_t> painted;  // the textures paint handlers drew meshes with during the current paint
    // working memory of a frame's paints, kept so a frame like the last allocates nothing
    std::vector<ui::MeshVertex> mesh_vertices;
    std::vector<std::uint64_t> drawn_keys, target_keys;
    std::unique_ptr<rendergraph::Graph> panel_graph;
    std::vector<std::uint64_t> change_levels;
    std::vector<ui::DrawList> target_lists;
    std::vector<Doc*> target_order, target_docs;
    std::string shown_by;
    std::uint64_t targets_submitted = 0;  // the graphics queue value of this frame's target panels' list, 0 when none drew
};

State& state() {
    static State* s = new State();
    return *s;
}

std::uint64_t encode(std::uint32_t index, std::uint32_t generation) { return (static_cast<std::uint64_t>(generation) << 32) | index; }

Slot* slot(std::uint64_t handle) {
    State& s = state();
    const auto index = static_cast<std::uint32_t>(handle & 0xFFFFFFFFu);
    if (index == 0 || index >= s.slots.size()) return nullptr;
    Slot& sl = s.slots[index];
    if (sl.generation != static_cast<std::uint32_t>(handle >> 32) || sl.element == nullptr) return nullptr;
    return &sl;
}

ui::Element* element(std::uint64_t handle) {
    Slot* sl = slot(handle);
    return sl != nullptr ? sl->element : nullptr;
}

// A call on a handle that is not alive (released, or of an element that was destroyed) says so once per call name and session.
void report_released(const char* call, std::uint64_t handle) {
    if (!state().released_reported.insert(call).second) return;
    core::emit(core::Severity::Error, "script-ui", std::string(call) + ": element " + std::to_string(handle) + " was released");
}
ui::Element* live_element(const char* call, std::uint64_t handle) {
    ui::Element* e = element(handle);
    if (e == nullptr && handle != 0) report_released(call, handle);
    return e;
}
Slot* live_slot(const char* call, std::uint64_t handle) {
    Slot* sl = slot(handle);
    if (sl == nullptr && handle != 0) report_released(call, handle);
    return sl;
}

std::uint64_t handle_of(ui::Element* e) {
    if (e == nullptr) return 0;
    State& s = state();
    if (const auto it = s.index.find(e); it != s.index.end()) return encode(it->second, s.slots[it->second].generation);
    std::uint32_t index;
    if (!s.free.empty()) { index = s.free.back(); s.free.pop_back(); }
    else { index = static_cast<std::uint32_t>(s.slots.size()); s.slots.emplace_back(); }
    s.slots[index].element = e;
    s.index.emplace(e, index);
    return encode(index, s.slots[index].generation);
}

void send(std::uint64_t handle, void* user, JageUiEvent& ev) {
    State& s = state();
    if (s.dispatch == nullptr || user == nullptr) return;
    ++s.dispatching;
    scripting::managed_call(s.dispatch, user, handle, &ev);
    --s.dispatching;
}

void send(ui::Element& e, std::uint32_t kind, JageUiEvent ev = {}) {
    State& s = state();
    const auto it = s.index.find(&e);
    if (it == s.index.end()) return;
    Slot& sl = s.slots[it->second];
    if ((sl.mask & (1u << kind)) == 0) return;
    ev.kind = kind;
    send(encode(it->second, sl.generation), sl.user, ev);
}

void send_panel(ui::Element& element, ui::Document& panel, std::uint32_t kind) {
    const auto found = state().panels.find(&panel);
    if (found == state().panels.end()) return;
    JageUiEvent event{};
    event.text = found->second->id;
    send(element, kind, event);
}

void on_destroy(ui::Element& e) {
    State& s = state();
    s.roots.erase(&e);
    const auto it = s.index.find(&e);
    if (it == s.index.end()) return;
    const std::uint32_t index = it->second;
    Slot& sl = s.slots[index];
    void* user = sl.user;
    const std::uint64_t handle = encode(index, sl.generation);
    s.index.erase(it);
    sl.element = nullptr;
    sl.user = nullptr;
    sl.mask = sl.trickle_mask = 0;
    (void)sl.owned.release();  // the element is being destroyed by whoever owned it
    ++sl.generation;
    s.free.push_back(index);
    if (user != nullptr) {
        JageUiEvent ev{};
        ev.kind = JAGE_UI_RELEASED;
        send(handle, user, ev);
    }
}

ui::Element* root_of(ui::Element* e) {
    while (e != nullptr && e->parent() != nullptr) e = e->parent();
    return e;
}

Doc* doc_of(ui::Element* e) {
    ui::Element* root = root_of(e);
    const auto it = state().roots.find(root);
    return it != state().roots.end() ? it->second : nullptr;
}

Doc* doc(std::uint64_t id) {
    const auto it = state().docs.find(id);
    return it != state().docs.end() ? it->second.get() : nullptr;
}

void collect_targets(State& s) {
    s.target_order.clear();
    for (const auto id : s.order) if (Doc* d = doc(id); d && d->panel.target_texture != 0) s.target_order.push_back(d);
}

void sort_documents() {
    State& s = state();
    s.order.clear();
    for (const auto& [id, document] : s.docs) { (void)document; s.order.push_back(id); }
    std::sort(s.order.begin(), s.order.end(), [&](std::uint64_t a, std::uint64_t b) {
        const auto aa = s.docs.at(a)->doc->sorting_order(), bb = s.docs.at(b)->doc->sorting_order();
        return aa != bb ? aa < bb : s.docs.at(a)->sequence < s.docs.at(b)->sequence;
    });
    collect_targets(s);
}

std::uint32_t modifiers_of(bool shift, bool ctrl, bool alt) { return (shift ? JAGE_MOD_SHIFT : 0u) | (ctrl ? JAGE_MOD_CONTROL : 0u) | (alt ? JAGE_MOD_ALT : 0u); }

static_assert(sizeof(JageUiEvent) == 120);
static_assert(JAGE_POINTER_MOUSE == static_cast<std::uint32_t>(ui::PointerType::Mouse));
static_assert(JAGE_POINTER_TOUCH == static_cast<std::uint32_t>(ui::PointerType::Touch));
static_assert(JAGE_POINTER_PEN == static_cast<std::uint32_t>(ui::PointerType::Pen));

ui::PointerType to_ui_pointer_type(platform::PointerKind kind) noexcept {
    switch (kind) {
        case platform::PointerKind::Touch: return ui::PointerType::Touch;
        case platform::PointerKind::Pen: return ui::PointerType::Pen;
        default: return ui::PointerType::Mouse;
    }
}

void send_pointer(ui::Element& element, ui::PointerEventRef& p) {
    const std::uint32_t kind = p.kind == "down" ? JAGE_UI_POINTER_DOWN : p.kind == "up" ? JAGE_UI_POINTER_UP : p.kind == "move" ? JAGE_UI_POINTER_MOVE : p.kind == "cancel" ? JAGE_UI_POINTER_CANCEL : JAGE_UI_WHEEL;
    State& s = state();
    const auto it = s.index.find(&element);
    if (it == s.index.end()) return;
    const Slot& sl = s.slots[it->second];
    if (((p.trickle_down ? sl.trickle_mask : sl.mask) & (1u << kind)) == 0) return;
    JageUiEvent ev{};
    ev.kind = kind;
    ev.button = p.button - 1;
    ev.panel_x = p.x; ev.panel_y = p.y;
    ui::Point local;
    if (element.world_to_local({p.x, p.y}, local)) { ev.x = local.x; ev.y = local.y; }
    ev.wheel_x = p.wheel_x; ev.wheel_y = p.wheel_y;
    ev.modifiers = modifiers_of(p.shift, p.ctrl, p.alt) | (p.trickle_down ? JAGE_UI_TRICKLE_DOWN : 0u);
    ev.value = static_cast<double>(p.pointer_id);
    ev.clicks = 1;
    ev.stop = p.prevented ? JAGE_UI_PREVENT_DEFAULT : 0u;
    ev.pressure = p.pressure;
    ev.radius = p.radius;
    ev.tilt_x = p.tilt_x;
    ev.tilt_y = p.tilt_y;
    ev.pointer_type = static_cast<std::uint32_t>(p.pointer_type);
    ev.pointer_flags = (p.eraser ? JAGE_POINTER_ERASER : 0u) | (p.barrel ? JAGE_POINTER_BARREL : 0u) | (p.upper ? JAGE_POINTER_UPPER : 0u);
    ev.turn = p.turn;
    send(encode(it->second, sl.generation), sl.user, ev);
    p.stopped = (ev.stop & JAGE_UI_STOP_PROPAGATION) != 0;
    p.prevented = (ev.stop & JAGE_UI_PREVENT_DEFAULT) != 0;
}

void send_key(ui::Element& element, ui::KeyboardEvent& k) {
    const std::uint32_t kind = k.down ? JAGE_UI_KEY_DOWN : JAGE_UI_KEY_UP;
    State& s = state();
    const auto it = s.index.find(&element);
    if (it == s.index.end()) return;
    const Slot& sl = s.slots[it->second];
    if (((k.trickle_down ? sl.trickle_mask : sl.mask) & (1u << kind)) == 0) return;
    JageUiEvent ev{};
    ev.kind = kind;
    ev.button = static_cast<std::int32_t>(k.key_code);
    ev.modifiers = modifiers_of(k.shift, k.ctrl, k.alt) | (k.super ? JAGE_MOD_SUPER : 0u) | (k.trickle_down ? JAGE_UI_TRICKLE_DOWN : 0u);
    ev.clicks = k.repeat ? 1u : 0u;
    ev.stop = k.prevented ? JAGE_UI_PREVENT_DEFAULT : 0u;
    send(encode(it->second, sl.generation), sl.user, ev);
    k.stopped = (ev.stop & JAGE_UI_STOP_PROPAGATION) != 0;
    k.prevented = (ev.stop & JAGE_UI_PREVENT_DEFAULT) != 0;
}

// A navigation event to an element's managed listeners in the phase it runs: the direction in button, the stop bits back into the event.
void send_navigation(ui::Element& x, ui::NavigationEvent& n) {
    std::uint32_t kind = 0;
    switch (n.kind) {
        case ui::NavigationEvent::Kind::Move: kind = n.trickle_down ? JAGE_UI_NAVIGATION_MOVE_TRICKLE : JAGE_UI_NAVIGATION_MOVE; break;
        case ui::NavigationEvent::Kind::Submit: kind = n.trickle_down ? JAGE_UI_SUBMIT_TRICKLE : JAGE_UI_SUBMIT; break;
        case ui::NavigationEvent::Kind::Cancel: kind = n.trickle_down ? JAGE_UI_CANCEL_TRICKLE : JAGE_UI_CANCEL; break;
    }
    State& s = state();
    const auto it = s.index.find(&x);
    if (it == s.index.end()) return;
    const Slot& sl = s.slots[it->second];
    if ((sl.mask & (1u << kind)) == 0) return;
    JageUiEvent ev{};
    ev.kind = kind;
    ev.button = static_cast<std::int32_t>(n.direction);
    ev.modifiers = modifiers_of(n.shift, n.ctrl, n.alt);
    ev.stop = n.prevented ? JAGE_UI_PREVENT_DEFAULT : 0u;
    send(encode(it->second, sl.generation), sl.user, ev);
    if ((ev.stop & JAGE_UI_STOP_PROPAGATION) != 0) n.stopped = true;
    if ((ev.stop & JAGE_UI_PREVENT_DEFAULT) != 0) n.prevented = true;
}

std::shared_ptr<ui::DeviceTextures> pages_for(rhi::Device& device) {
    auto& held = state().page_sets[&device];
    if (auto pages = held.lock()) return pages;
    auto pages = std::make_shared<ui::DeviceTextures>(device);
    held = pages;
    return pages;
}

static std::atomic<std::uint64_t>& font_sets_made() {
    static std::atomic<std::uint64_t> made{0};
    return made;
}

// An editor's database that has not listed the folder yet is asked again once it has.
bool fonts_can_be_looked_up() {
    const assets::Database* live = host().assets;
    return live == nullptr || !host().editor || live->listed();
}

void look_for_due_fonts() {
    if (state().project_fonts_due && !state().texts_beside && !state().texts_awaited && fonts_can_be_looked_up()) ui_project_fonts();
}

// The faces read from here on take their page sets from the bound project; `made` are its sets if a job has them already.
void take_glyph_sets(State& s, std::shared_ptr<ui::ProjectGlyphSets> made) {
    s.glyph_project = project_folder();
    s.glyph_sets = made != nullptr ? std::move(made) : std::make_shared<ui::ProjectGlyphSets>(s.glyph_project, ui::engine_font_directory());
    s.fonts->set_page_source([sets = s.glyph_sets](const std::string& path, const assets::Font& font, const core::Sha256& hash, const assets::GlyphPageParams& params, assets::GlyphPageSet& out) { return sets->set_for(path, font, hash, out, params); });
}

std::shared_ptr<ui::FontSet> fonts() {
    State& s = state();
    if (!s.fonts) {
        font_sets_made().fetch_add(1, std::memory_order_relaxed);
        s.fonts = std::make_shared<ui::FontSet>();
        take_glyph_sets(s, s.texts != nullptr ? s.texts->sets : nullptr);
        std::string error;
        std::vector<std::string> missing;
        if (!ui::load_default_fonts(*s.fonts, error, {}, &missing, s.system_font.pixel_size)) core::emit(core::Severity::Warning, "script-ui", "default fonts: " + error + "; text measures 0.6 em per character");
        s.glyph_sets->name_default_faces(*s.fonts);  // a built client: a per-user record of a default face starts its read at load
        if (!missing.empty() && !s.glyph_sets->built()) core::emit(core::Severity::Warning, "script-ui", ui::missing_default_fonts_text({}, missing));  // a built client ships its languages' faces
        // Latin, Greek and Cyrillic from Noto Sans SC, which carries them: a game's text needs no font asset to show
        ui::add_noto_sc_latin_scripts(*s.fonts);
        (void)ui::add_system_font(*s.fonts, s.system_font);  // font-family: system; without a platform font that text draws with the faces above
        s.project_fonts.clear();
        s.font_reads.clear();
        s.font_stamp = {};
        if (!s.texts_awaited) ui_project_fonts();
        if (!s.screen_canvases.empty() || s.canvas_hdr) {
            gate();  // registering syncs the set's pages on the device
            for (auto& entry : s.screen_canvases) entry.second->register_fonts(*s.fonts);
            if (s.canvas_hdr) s.canvas_hdr->register_fonts(*s.fonts);
        }
    }
    look_for_due_fonts();
    return s.fonts;
}

void adopt_root(Doc& d) { state().roots[&d.doc->root()] = &d; }


ui::Key ui_key(std::uint32_t k) {
    using PK = platform::Key;
    switch (static_cast<PK>(k)) {
        case PK::D0: case PK::Kp0: return ui::Key::D0;
        case PK::D1: case PK::Kp1: return ui::Key::D1;
        case PK::D2: case PK::Kp2: return ui::Key::D2;
        case PK::D3: case PK::Kp3: return ui::Key::D3;
        case PK::D4: case PK::Kp4: return ui::Key::D4;
        case PK::D5: case PK::Kp5: return ui::Key::D5;
        case PK::D6: case PK::Kp6: return ui::Key::D6;
        case PK::D7: case PK::Kp7: return ui::Key::D7;
        case PK::D8: case PK::Kp8: return ui::Key::D8;
        case PK::D9: case PK::Kp9: return ui::Key::D9;
        case PK::Period: case PK::Comma: case PK::KpDecimal: return ui::Key::Decimal;
        case PK::Minus: case PK::KpSubtract: return ui::Key::Minus;

        case PK::Tab: return ui::Key::Tab;
        case PK::Enter: case PK::KpEnter: return ui::Key::Enter;
        case PK::Escape: return ui::Key::Escape;
        case PK::Space: return ui::Key::Space;
        case PK::Backspace: return ui::Key::Backspace;
        case PK::Delete: return ui::Key::Delete;
        case PK::Left: return ui::Key::Left;
        case PK::Right: return ui::Key::Right;
        case PK::Up: return ui::Key::Up;
        case PK::Down: return ui::Key::Down;
        case PK::Home: return ui::Key::Home;
        case PK::End: return ui::Key::End;
        case PK::PageUp: return ui::Key::PageUp;
        case PK::PageDown: return ui::Key::PageDown;
        case PK::A: return ui::Key::A;
        case PK::C: return ui::Key::C;
        case PK::V: return ui::Key::V;
        case PK::X: return ui::Key::X;
        case PK::Z: return ui::Key::Z;
        case PK::Y: return ui::Key::Y;
        default: break;
    }
    if (k >= static_cast<std::uint32_t>(PK::F1) && k <= static_cast<std::uint32_t>(PK::F12))
        return static_cast<ui::Key>(static_cast<std::uint32_t>(ui::Key::F1) + (k - static_cast<std::uint32_t>(PK::F1)));
    return ui::Key::None;
}

// The panel's scale: 1, or Unity's ScaleWithScreenSize (a linear blend of the width and height ratios by match, shrink or expand).
float panel_scale(const JageUiPanel& p, float target_w, float target_h) {
    ui::PanelScaling s;
    switch (p.scale_with_screen) {
        case JAGE_UI_SCALE_WITH_SCREEN_SIZE: s.mode = ui::PanelScaleMode::ScaleWithScreenSize; break;
        case JAGE_UI_SCALE_WITH_SCREEN_SHRINK: s.mode = ui::PanelScaleMode::ScaleWithScreenSize; s.match_mode = ui::PanelScreenMatchMode::Shrink; break;
        case JAGE_UI_SCALE_WITH_SCREEN_EXPAND: s.mode = ui::PanelScaleMode::ScaleWithScreenSize; s.match_mode = ui::PanelScreenMatchMode::Expand; break;
        case JAGE_UI_SCALE_CONSTANT_PHYSICAL_SIZE: s.mode = ui::PanelScaleMode::ConstantPhysicalSize; break;
        default: s.mode = ui::PanelScaleMode::ConstantPixelSize; break;
    }
    s.reference_width = p.reference_width;
    s.reference_height = p.reference_height;
    s.match = p.match;
    s.scale = p.scale;
    return ui::panel_scale(s, target_w, target_h, pointer_scale());
}

// The target the panel draws into: its texture, else the screen; headless, the reference size or 1920 x 1080.
void target_size(const Doc& d, float& w, float& h) {
    JageTextureInfo info{};
    if (d.surface) { w = d.width; h = d.height; return; }
    if (d.panel.target_texture != 0 && api().texture_info(d.panel.target_texture, &info) != 0) { w = static_cast<float>(info.width); h = static_cast<float>(info.height); return; }
    if (host().width != 0 && host().height != 0) { w = static_cast<float>(host().width); h = static_cast<float>(host().height); return; }
    w = d.panel.reference_width > 0 ? d.panel.reference_width : 1920.0f;
    h = d.panel.reference_height > 0 ? d.panel.reference_height : 1080.0f;
}

void refresh_insets(Doc& d) {
    if (d.custom_insets) return;
    if (d.surface || d.panel.target_texture != 0) { d.doc->set_safe_insets({}); return; }
    const auto area = host().geometry ? host().safe_area : platform::safe_area_insets(host().window);
    float w = 0, h = 0;
    target_size(d, w, h);
    const float scale = pointer_scale() / panel_scale(d.panel, w, h);
    d.doc->set_safe_insets({area.top * scale, area.right * scale, area.bottom * scale, area.left * scale});
}

void layout_size(Doc& d) {
    refresh_insets(d);
    if (d.width > 0 && d.height > 0) { d.doc->set_size(d.width, d.height); return; }
    float w = 0, h = 0;
    target_size(d, w, h);
    const float scale = panel_scale(d.panel, w, h);
    d.doc->set_size(w / scale, h / scale);
    d.doc->set_pixel_grid(scale);  // a panel lays out on its target's pixel grid
    if (d.painter) d.painter->set_pixel_grid(scale);
}

void ensure_measure(Doc& d) {
    if (d.measured) return;
    d.measured = true;
    if (!d.painter) {
        d.painter = std::make_unique<ui::Painter>(fonts(), &state().text_scratch);
        d.painter->set_image_provider(state().images);
    }
    d.painter->set_pixel_grid(d.doc->pixel_grid());
    d.doc->set_measure(d.painter->measure());
    d.doc->set_caret_locator(d.painter->caret_locator());
}

bool screen(const Doc* d) { return d != nullptr && !d->surface && d->panel.target_texture == 0; }

bool visible_screen(const Doc* d) {
    if (!screen(d) || d->passive) return false;
    const auto& root = d->doc->root().style();
    return root.display != ui::Display::None && root.visibility != ui::Visibility::Hidden;
}

bool panel_input(const Doc* d) {
    if (!d || !d->panel_input || d->surface != state().panel_world) return false;
    const auto& style = d->doc->root().style();
    return style.display != ui::Display::None && style.visibility != ui::Visibility::Hidden;
}

bool input_screen(const Doc* d) {
    if (!visible_screen(d)) return false;
    const auto& order = state().order;
    for (auto it = order.rbegin(); it != order.rend() && *it != d->id; ++it) {
        const Doc* front = doc(*it);
        if (visible_screen(front) && front->doc->modal()) return false;
    }
    return true;
}

void focus_cues(bool visible) {
    State& s = state();
    if (s.focus_visible == visible) return;
    s.focus_visible = visible;
    for (const auto& [id, d] : s.docs) if (screen(d.get()) || panel_input(d.get())) d->doc->set_focus_visible(visible);
}

// A direct touch's UI pointer id is its finger id plus one; the mouse is pointer 0.
bool touch_pointer(const platform::Event& e, std::uint32_t& pointer) {
    if (e.indirect || e.touch == std::numeric_limits<std::uint32_t>::max()) return false;
    pointer = e.touch + 1u;
    return true;
}

bool panel_point(float x, float y, ui::WorldPanelHit& hit, const Doc* captured = nullptr) {
    auto& s = state();
    if (!s.panel_world) return false;
    auto& h = s.surfaces.at(s.panel_world);
    if (!h.camera.valid || !h.width || !h.height) return false;
    const schema::Vec2 point{x * pointer_scale(), y * pointer_scale()};
    const auto& c = h.camera;
    const auto ray = renderer::screen_point_to_ray(c.camera, c.world, h.width, h.height, point);
    if (captured) {
        const auto* panel = h.view->find(captured->panel_entity);
        return panel && ui::project_on_world_panel(*panel, ray, hit);
    }
    const auto v = renderer::screen_to_viewport_point(c.camera, h.width, h.height, {point.x, point.y, 0});
    auto* world = ui_presented();
    return world && world->id() == s.panel_world && v.x >= 0 && v.y >= 0 && v.x <= 1 && v.y <= 1 &&
           ui::pick_world_panel(*world, h.view->surfaces(), ray, 0, hit);
}

// The screen panel a pointer at window point x, y goes to: a capture first, then the front one with an element under it other than its root; null: none.
Doc* pointer_taker(float x, float y, std::uint32_t pointer, bool press = false) {
    State& s = state();
    if (!press && s.panel_world) for (const auto& o : s.owners)
        if (o.pointer == pointer && o.held && !o.ending && !o.cancelled && panel_input(doc(o.doc))) return doc(o.doc);
    for (auto it = s.order.rbegin(); it != s.order.rend(); ++it) {
        Doc* candidate = doc(*it);
        // a new press is held by an explicit capture only: a pressed element belongs to the contact before it
        if (!visible_screen(candidate)) continue;
        if ((press ? candidate->doc->explicit_capture(pointer) : candidate->doc->captured(pointer)) != nullptr) return candidate;
        if (candidate->doc->modal()) break;
    }
    for (auto it = s.order.rbegin(); it != s.order.rend(); ++it) {
        Doc* candidate = doc(*it);
        if (!visible_screen(candidate)) continue;
        float w = 0, h = 0;
        target_size(*candidate, w, h);
        const float scale = pointer_scale() / panel_scale(candidate->panel, w, h);
        const ui::Element* hit = ui::pick(candidate->doc->root(), x * scale, y * scale);
        if (candidate->doc->modal() || (hit != nullptr && hit != &candidate->doc->root())) return candidate;
    }
    ui::WorldPanelHit hit;
    if (panel_point(x, y, hit))
        for (auto& [id, d] : s.docs) if (panel_input(d.get()) && d->panel_entity == hit.entity) return d.get();
    return nullptr;
}

bool takes_pointer(const Doc& document, float x, float y, std::uint32_t pointer) {
    const Doc* taker = pointer_taker(x, y, pointer);
    return taker == &document || (!taker && !document.surface);
}

Doc* keyboard_taker() {
    State& s = state();
    Doc* top = nullptr;
    for (auto it = s.order.rbegin(); it != s.order.rend(); ++it) {
        Doc* candidate = doc(*it);
        if (!visible_screen(candidate)) continue;
        if (top == nullptr) top = candidate;
        if (candidate->doc->focused() != nullptr) return candidate;
        if (candidate->doc->modal()) return top;
    }
    if (auto* focused = doc(s.panel_focus); panel_input(focused)) return focused;
    return top;
}

bool takes_keyboard(const Doc& document) {
    return keyboard_taker() == &document;
}

void blur_other_screen_documents(std::uint64_t keep_id) {
    State& s = state();
    s.panel_focus = doc(keep_id) && doc(keep_id)->surface ? keep_id : 0;
    for (const std::uint64_t id : s.frame_order) {
        if (id == keep_id) continue;
        if (Doc* other = doc(id); (input_screen(other) || panel_input(other)) && other->doc->focused() != nullptr)
            other->doc->focus(nullptr);
    }
}

Owner* owner(std::uint32_t pointer, bool ending = false) {
    for (Owner& o : state().owners) if (o.held && o.pointer == pointer && (ending || !o.ending)) return &o;
    return nullptr;
}

void hold(std::uint32_t pointer, std::uint64_t document, float x, float y,
          float pressure = 1.0f, float radius = 0.0f, float tilt_x = 0.0f, float tilt_y = 0.0f,
          platform::PointerKind kind = platform::PointerKind::Touch, bool eraser = false) {
    Owner* o = owner(pointer);
    for (Owner& free : state().owners) if (o == nullptr && !free.held) o = &free;
    if (o != nullptr) *o = Owner{pointer, document, x, y, pressure, radius, tilt_x, tilt_y, kind, eraser, true, false};
}

void let_go(std::uint32_t pointer) {
    if (Owner* o = owner(pointer)) o->ending = true;
}

// A window event's pointer in an editor's game view: its target points (set_pointer_view).
platform::Event viewed(const platform::Event& in) {
    platform::Event e = in;
    switch (e.type) {
        case platform::EventType::MouseMove: case platform::EventType::MouseDown: case platform::EventType::MouseUp:
        case platform::EventType::TouchBegan: case platform::EventType::TouchMoved: case platform::EventType::TouchEnded: case platform::EventType::TouchCancelled:
        case platform::EventType::PenHover:
            view_point(e.x, e.y);
            e.radius *= view_scale();
            break;
        default: break;
    }
    return e;
}

// The pointer's window position in target points; false where the window has seen none.
bool viewed_position(std::uint32_t window, float& x, float& y) {
    if (!platform::pointer_position(window, x, y)) return false;
    view_point(x, y);
    return true;
}

// Once per input frame, before the game or the UI reads it: which document each press of the frame belongs to.
void claim_frame() {
    State& s = state();
    const std::uint64_t frame = platform::input_frame();
    if (s.claimed_frame == frame) return;
    s.claimed_frame = frame;
    s.claims.clear();
    for (Owner& o : s.owners) if (o.ending) o.held = false;
    if (input_is_closed()) return;
    const auto events = platform::frame_events();
    for (std::size_t i = 0; i < events.size(); ++i) {
        const platform::Event e = viewed(events[i]);
        std::uint32_t pointer = 0;
        if (e.window != host().window) continue;
        if (e.type == platform::EventType::TouchBegan) { if (!touch_pointer(e, pointer)) continue; }
        else if (e.type != platform::EventType::MouseDown || e.button != platform::MouseButton::Left) continue;
        const Doc* taker = pointer_taker(e.x, e.y, pointer, true);
        s.claims.push_back(Claim{i, pointer, taker != nullptr ? taker->id : kEveryDocument});
    }
}

std::uint64_t claim_of(std::size_t event) {
    for (const Claim& c : state().claims) if (c.event == event) return c.doc;
    return kEveryDocument;
}

bool holds(std::uint64_t document) { return document != kEveryDocument && (screen(doc(document)) || panel_input(doc(document))); }

constexpr platform::MouseButton kButtons[] = {platform::MouseButton::Left, platform::MouseButton::Right, platform::MouseButton::Middle, platform::MouseButton::Button4, platform::MouseButton::Button5};

struct ContactMeta {
    float pressure = 0.0f, radius = 0.0f, tilt_x = 0.0f, tilt_y = 0.0f;
    platform::PointerKind kind = platform::PointerKind::Touch;
    bool eraser = false, barrel = false, upper = false;
    float turn = 0.0f;
};

void send_touch(Doc& d, const platform::Event& e, std::uint32_t pointer, bool settle, const ContactMeta& settle_meta) {
    float w = 0, h = 0;
    target_size(d, w, h);
    const float to_panel = pointer_scale() / panel_scale(d.panel, w, h);
    ui::PointerEvent touch;
    touch.x = e.x * to_panel; touch.y = e.y * to_panel;
    if (d.surface) {
        ui::WorldPanelHit hit;
        if (e.type == platform::EventType::TouchCancelled || !panel_point(e.x, e.y, hit, &d)) {
            d.doc->pointer_cancel(pointer);
            return;
        }
        touch.x = hit.x; touch.y = hit.y;
    }
    touch.pointer_id = pointer;
    touch.touch = true;
    touch.button = ui::PointerButton::Left;
    touch.shift = e.mods.shift;
    touch.ctrl = e.mods.control;
    touch.alt = e.mods.alt;
    touch.pressure = e.pressure;
    touch.radius = e.radius * to_panel;
    touch.tilt_x = e.tilt_x;
    touch.tilt_y = e.tilt_y;
    touch.pointer_type = to_ui_pointer_type(e.pointer_kind);
    touch.eraser = e.eraser;
    touch.barrel = e.barrel;
    touch.upper = e.upper;
    touch.turn = e.turn;
    if (e.type == platform::EventType::TouchBegan) d.doc->pointer_down(touch);
    else if (e.type == platform::EventType::TouchMoved) d.doc->pointer_move(touch);
    else if (e.type == platform::EventType::TouchEnded) {
        const std::uint64_t id = d.id;
        if (settle) {
            ui::PointerEvent move = touch;
            move.pressure = settle_meta.pressure;
            move.radius = settle_meta.radius * to_panel;
            move.tilt_x = settle_meta.tilt_x;
            move.tilt_y = settle_meta.tilt_y;
            move.pointer_type = to_ui_pointer_type(settle_meta.kind);
            move.eraser = settle_meta.eraser;
            move.barrel = settle_meta.barrel;
            move.upper = settle_meta.upper;
            move.turn = settle_meta.turn;
            d.doc->pointer_move(move);
        }
        if (Doc* live = doc(id)) live->doc->pointer_up(touch);
    } else d.doc->pointer_cancel(pointer);
}

// A touch goes to the document that claimed its press until it ends; one no element claimed reaches every document at its press and end only.
void route_touch(const platform::Event& e, std::size_t index) {
    State& s = state();
    std::uint32_t pointer = 0;
    if (!touch_pointer(e, pointer)) return;
    std::uint64_t target = 0;
    bool settle = false;
    ContactMeta settle_meta{e.pressure, e.radius, e.tilt_x, e.tilt_y, e.pointer_kind, e.eraser, e.barrel, e.upper, e.turn};
    const auto keep = [&e](Owner& o) { o.barrel = e.barrel; o.upper = e.upper; o.turn = e.turn; };
    if (e.type == platform::EventType::TouchBegan) {
        target = claim_of(index);
        if (target == kEveryDocument && state().panel_focus) blur_other_screen_documents(0);
        hold(pointer, target, e.x, e.y, e.pressure, e.radius, e.tilt_x, e.tilt_y, e.pointer_kind, e.eraser);
        if (Owner* const o = owner(pointer)) keep(*o);
    } else if (Owner* o = owner(pointer)) {
        if (o->cancelled) {
            if (e.type == platform::EventType::TouchEnded || e.type == platform::EventType::TouchCancelled) let_go(pointer);
            return;
        }
        target = o->doc;
        settle = e.type == platform::EventType::TouchEnded && (o->x != e.x || o->y != e.y);
        settle_meta = ContactMeta{o->pressure, o->radius, o->tilt_x, o->tilt_y, o->kind, o->eraser, o->barrel, o->upper, o->turn};
        o->x = e.x; o->y = e.y;
        if (e.type == platform::EventType::TouchMoved) {
            o->pressure = e.pressure;
            o->radius = e.radius;
            o->tilt_x = e.tilt_x;
            o->tilt_y = e.tilt_y;
            o->kind = e.pointer_kind;
            o->eraser = e.eraser;
            keep(*o);
        }
    } else return;
    if (e.type == platform::EventType::TouchEnded || e.type == platform::EventType::TouchCancelled) let_go(pointer);
    const bool unclaimed_end = target == kEveryDocument && (e.type == platform::EventType::TouchEnded || e.type == platform::EventType::TouchCancelled);
    if (e.type != platform::EventType::TouchBegan && !unclaimed_end && !panel_input(doc(target)))
        for (auto it = s.order.rbegin(); it != s.order.rend(); ++it) {
            const Doc* candidate = doc(*it);
            if (!visible_screen(candidate)) continue;
            if (candidate->doc->captured(pointer) != nullptr) { target = candidate->id; break; }
            if (candidate->doc->modal()) break;
        }
    if (target != kEveryDocument) {
        if (!input_screen(doc(target)) && !panel_input(doc(target))) return;
        if (e.type == platform::EventType::TouchBegan) blur_other_screen_documents(target);
        if (Doc* d = doc(target); input_screen(d) || panel_input(d)) send_touch(*d, e, pointer, settle, settle_meta);
        return;
    }
    if (e.type == platform::EventType::TouchMoved) return;
    for (const std::uint64_t id : s.frame_order) if (Doc* d = doc(id); input_screen(d)) send_touch(*d, e, pointer, false, settle_meta);
}

// A screen panel takes the window's other events in their order: pointer, buttons, wheel, keys and focus.
void route_window_event(Doc& d, const platform::Event& e, std::string_view typed) {
    float w = 0, h = 0;
    target_size(d, w, h);
    const float to_panel = pointer_scale() / panel_scale(d.panel, w, h);  // window points to the panel's layout
    const std::uint32_t window = host().window;
    const std::uint32_t gate = host().input_gate.load(std::memory_order_relaxed);
    ui::PointerEvent pe;
    // the pointer goes where an event says it is, a press and a release included: no move has to come before them
    const auto place = [&](float x, float y, std::uint32_t pointer_id = 0, bool hover_attrs = false, float move_pressure = 0.0f) {
        if (!takes_pointer(d, x, y, pointer_id)) { d.last_x = d.last_y = kPointerAway; d.doc->pointer_leave(); return; }
        pe.pointer_id = pointer_id;
        pe.x = x * to_panel;
        pe.y = y * to_panel;
        if (d.surface) {
            ui::WorldPanelHit hit;
            if (!panel_point(x, y, hit, &d)) { d.doc->pointer_cancel(pointer_id); return; }
            pe.x = hit.x;
            pe.y = hit.y;
        }
        pe.shift = e.mods.shift;
        pe.ctrl = e.mods.control;
        pe.alt = e.mods.alt;
        pe.button = ui::PointerButton::None;
        pe.pressure = move_pressure;
        pe.radius = hover_attrs ? e.radius * to_panel : 0.0f;
        pe.tilt_x = hover_attrs ? e.tilt_x : 0.0f;
        pe.tilt_y = hover_attrs ? e.tilt_y : 0.0f;
        pe.pointer_type = hover_attrs ? to_ui_pointer_type(e.pointer_kind) : ui::PointerType::Mouse;
        pe.eraser = hover_attrs && e.eraser;
        pe.barrel = hover_attrs && e.barrel;
        pe.upper = hover_attrs && e.upper;
        pe.turn = hover_attrs ? e.turn : 0.0f;
        const bool same = pe.x == d.last_x && pe.y == d.last_y &&
                          (!hover_attrs || (pe.pointer_type == d.last_pointer_type && pe.tilt_x == d.last_tilt_x && pe.tilt_y == d.last_tilt_y && pe.eraser == d.last_eraser && pe.barrel == d.last_barrel && pe.upper == d.last_upper && pe.turn == d.last_turn));
        if (same) return;
        d.doc->pointer_move(pe);
        d.last_x = pe.x;
        d.last_y = pe.y;
        d.last_tilt_x = pe.tilt_x;
        d.last_tilt_y = pe.tilt_y;
        d.last_pointer_type = pe.pointer_type;
        d.last_eraser = pe.eraser;
        d.last_barrel = pe.barrel;
        d.last_upper = pe.upper;
        d.last_turn = pe.turn;
    };
    switch (e.type) {
        case platform::EventType::MouseMove: {
            const float mp = e.pressure > 0.0f ? e.pressure : (d.mouse_buttons != 0 ? 1.0f : 0.0f);
            if (!platform::cursor_captured(window)) place(e.x, e.y, 0, false, mp);
            break;
        }
        case platform::EventType::PenHover: {
            d.pen_hovering = true;
            const std::uint32_t pen_ptr = e.touch != std::numeric_limits<std::uint32_t>::max() ? e.touch + 1u : 0u;
            place(e.x, e.y, pen_ptr, true, 0.0f);
            break;
        }
        case platform::EventType::PenLeave:
            d.pen_hovering = false;
            d.doc->pointer_leave();
            d.last_x = d.last_y = kPointerAway;
            break;
        case platform::EventType::MouseDown: case platform::EventType::MouseUp: {
            if ((gate & JAGE_INPUT_GATE_MOUSE_BUTTONS) != 0) break;
            const ui::PointerButton button = e.button == platform::MouseButton::Left ? ui::PointerButton::Left : e.button == platform::MouseButton::Right ? ui::PointerButton::Right
                                           : e.button == platform::MouseButton::Middle ? ui::PointerButton::Middle : ui::PointerButton::None;
            const std::uint32_t bit = button != ui::PointerButton::None ? (1u << static_cast<std::uint32_t>(button)) : 0u;
            const float pre_pressure = d.mouse_buttons != 0 ? 1.0f : 0.0f;
            if (e.type == platform::EventType::MouseUp) d.mouse_buttons &= ~bit;
            if (button == ui::PointerButton::None || !takes_pointer(d, e.x, e.y, 0)) break;
            place(e.x, e.y, 0, false, pre_pressure);
            if (d.closed) return;
            if (e.type == platform::EventType::MouseDown) d.mouse_buttons |= bit;
            pe.button = button;
            pe.pressure = e.type == platform::EventType::MouseDown ? (e.pressure > 0.0f ? e.pressure : 1.0f) : 0.0f;
            if (e.type == platform::EventType::MouseDown) d.doc->pointer_down(pe); else d.doc->pointer_up(pe);
            break;
        }
        case platform::EventType::MouseScroll: {
            if ((gate & JAGE_INPUT_GATE_MOUSE_BUTTONS) != 0) break;
            float x = 0, y = 0;
            if (!viewed_position(window, x, y) || !takes_pointer(d, x, y, 0)) break;
            place(x, y, 0, false, d.mouse_buttons != 0 ? 1.0f : 0.0f);
            if (d.closed) return;
            pe.pressure = 0.0f;
            pe.pointer_type = ui::PointerType::Mouse;
            pe.wheel_x = e.x * ui::kWheelUnitsPerNotch;
            pe.wheel_y = e.y * ui::kWheelUnitsPerNotch;
            d.doc->pointer_wheel(pe);
            break;
        }
        case platform::EventType::WindowBlur:
            // what was pressed is let go without a click; the ups that follow find nothing held
            d.pen_hovering = false;
            d.mouse_buttons = 0;
            d.last_x = d.last_y = kPointerAway;  // Document::window_blur reaches every document in route_input
            break;
        case platform::EventType::MouseLeave:
            // with no button down and no hovering pen the hover ends where the pointer left; a drag goes on outside the window
            if (!d.pen_hovering && std::none_of(std::begin(kButtons), std::end(kButtons), [](platform::MouseButton b) { return platform::mouse_down(b); })) {
                d.doc->pointer_leave();
                d.last_x = d.last_y = kPointerAway;
            }
            break;
        case platform::EventType::KeyDown: case platform::EventType::KeyUp: {
            if ((gate & JAGE_INPUT_GATE_KEYS) != 0 || !takes_keyboard(d)) break;
            ui::KeyEvent key{ui_key(static_cast<std::uint32_t>(platform::shortcut_key(e))), e.mods.shift, e.mods.control, e.mods.alt, e.repeat};
            key.key_code = static_cast<std::uint32_t>(e.key);
            key.super = e.mods.super;
            key.text_supplied = !typed.empty();
            if (e.repeat && key.key >= ui::Key::Left && key.key <= ui::Key::Down) break;
            if (e.type == platform::EventType::KeyDown && (key.key == ui::Key::Tab || key.key == ui::Key::Enter || key.key == ui::Key::Escape ||
                key.key == ui::Key::Space || (key.key >= ui::Key::Left && key.key <= ui::Key::Down))) focus_cues(true);
            if (e.type != platform::EventType::KeyDown) d.doc->key_up(key);
            else if (d.doc->key_down(key) && e.back) platform::take_back();  // a taken Back runs no platform default
            break;
        }
        default: break;
    }
}

void route_navigation(float dt, bool lost) {
    NavigationInput& input = state().navigation;
    const auto frame = platform::input_frame();
    if (frame == input.frame) return;
    input.frame = frame;
    const auto gated = [] { return (host().input_gate.load(std::memory_order_relaxed) & JAGE_INPUT_GATE_KEYS) != 0; };
    const Doc* top = lost || gated() ? nullptr : keyboard_taker();
    const std::uint64_t target = top != nullptr ? top->id : 0;
    using Key = platform::Key;
    constexpr ui::NavigationButtons buttons{};
    const auto send_key = [&](Key code, bool shift, bool repeat, bool keyboard = false) {
        Doc* d = doc(target);
        if (!d || gated() || !takes_keyboard(*d)) return;
        focus_cues(true);
        ui::KeyEvent key{ui_key(static_cast<std::uint32_t>(code)), shift};
        key.key_code = static_cast<std::uint32_t>(code);
        key.repeat = repeat;
        key.navigation_repeat = repeat;
        key.offered = !keyboard;
        key.from_gamepad = !keyboard;
        if (keyboard) {
            key.shift = platform::key_down(Key::LeftShift) || platform::key_down(Key::RightShift);
            key.ctrl = platform::key_down(Key::LeftControl) || platform::key_down(Key::RightControl);
            key.alt = platform::key_down(Key::LeftAlt) || platform::key_down(Key::RightAlt);
            key.super = platform::key_down(Key::LeftSuper) || platform::key_down(Key::RightSuper);
        }
        (void)d->doc->key_down(key);
    };
    constexpr Key arrows[] = {Key::Left, Key::Right, Key::Up, Key::Down};
    for (std::size_t i = 0; i < input.arrows.size(); ++i) {
        const auto code = arrows[i];
        const auto direction = platform::key_down(code) ? code : Key::Unknown;
        if (input.arrows[i].repeat(direction, target, dt, platform::key_pressed(code))) send_key(code, false, true, true);
    }
    for (std::uint32_t i = 0; i < platform::kMaxGamepads; ++i) {
        auto& hold = input.pads[i];
        const auto pad = platform::gamepad_snapshot(i);
        const auto direction = ui::pad_direction(pad, hold.key());
        const bool pressed = direction != Key::Unknown && direction != hold.key();
        const bool repeat = hold.repeat(direction, target, dt);
        if (target == 0 || !pad.connected) continue;
        if (pressed || repeat) send_key(direction, false, repeat);
        if (platform::gamepad_pressed(i, buttons.previous)) send_key(Key::Tab, true, false);
        if (platform::gamepad_pressed(i, buttons.next)) send_key(Key::Tab, false, false);
        if (platform::gamepad_pressed(i, buttons.submit)) send_key(Key::Enter, false, false);
        if (platform::gamepad_pressed(i, buttons.cancel)) send_key(Key::Escape, false, false);
    }
}

void cancel_panel(Doc& d);

// The frame's window events in their order, each to the screen panels it reaches, then what the frame leaves.
void route_input(float dt) {
    State& s = state();
    if (input_is_closed()) { route_navigation(dt, true); return; }
    bool blocked = false;
    for (auto it = s.frame_order.rbegin(); it != s.frame_order.rend(); ++it) {
        Doc* d = doc(*it);
        if (!screen(d)) continue;
        const bool covered = blocked || !visible_screen(d);
        if (!covered && d->doc->modal()) blocked = true;
        if (d->covered == covered) continue;
        d->covered = covered;
        d->last_x = d->last_y = kNoPointer;
        if (covered) {
            d->mouse_buttons = 0;
            for (Owner& o : s.owners) if (o.doc == d->id) o.cancelled = true;
            d->doc->pointer_cancel();
        }
    }
    if (blocked && s.panel_world) for (const auto id : s.frame_order) {
        if (Doc* d = doc(id); panel_input(d)) cancel_panel(*d);
    }
    const std::uint32_t window = host().window;
    const auto typed = platform::frame_text_copy();  // a frame with text types its characters, its character keys stay out
    const auto events = platform::frame_events();
    bool lost = false;  // the focus went in this frame: the ups the platform sends after it move and click nothing
    for (std::size_t i = 0; i < events.size(); ++i) {
        const std::uint32_t gate = host().input_gate.load(std::memory_order_relaxed);
        const platform::Event e = viewed(events[i]);
        if (e.window != window) continue;
        if (lost && !e.injected && (e.type == platform::EventType::MouseUp || e.type == platform::EventType::KeyUp)) continue;
        if (e.type == platform::EventType::MouseMove || e.type == platform::EventType::MouseDown || e.type == platform::EventType::MouseScroll ||
            e.type == platform::EventType::TouchBegan || e.type == platform::EventType::PenHover) focus_cues(false);
        switch (e.type) {
            case platform::EventType::TouchBegan: case platform::EventType::TouchMoved:
            case platform::EventType::TouchEnded: case platform::EventType::TouchCancelled:
                route_touch(e, i);
                continue;
            case platform::EventType::WindowBlur:
                lost = true;
                s.hand = {};
                for (Owner& o : s.owners) o.held = false;
                for (const auto& [id, d] : s.docs) d->doc->window_blur();  // screen and texture panels alike
                break;
            case platform::EventType::WindowFocus:
                lost = false;
                for (const auto& [id, d] : s.docs) d->doc->window_focus();
                break;
            case platform::EventType::MouseDown: {
                if ((gate & JAGE_INPUT_GATE_MOUSE_BUTTONS) != 0) continue;
                if (e.button == platform::MouseButton::Left)
                    hold(0, claim_of(i), e.x, e.y, e.pressure > 0.0f ? e.pressure : 1.0f, 0.0f, 0.0f, 0.0f, platform::PointerKind::Mouse, false);
                if (Doc* taker = pointer_taker(e.x, e.y, 0); taker != nullptr) {
                    const std::uint64_t taker_id = taker->id;
                    if (e.button == platform::MouseButton::Left || e.button == platform::MouseButton::Right || e.button == platform::MouseButton::Middle)
                        blur_other_screen_documents(taker_id);
                    if (Doc* d = doc(taker_id); input_screen(d) || panel_input(d)) route_window_event(*d, e, typed);
                } else {
                    if (s.panel_focus) blur_other_screen_documents(0);
                    for (const std::uint64_t id : s.frame_order) if (Doc* d = doc(id); input_screen(d)) route_window_event(*d, e, typed);
                }
                continue;
            }
            case platform::EventType::MouseUp: {
                if ((gate & JAGE_INPUT_GATE_MOUSE_BUTTONS) != 0) continue;
                const auto* held = owner(0);
                if (held && held->cancelled) { let_go(0); continue; }
                if (Doc* taker = pointer_taker(e.x, e.y, 0); taker != nullptr) route_window_event(*taker, e, typed);
                else for (const std::uint64_t id : s.frame_order) if (Doc* d = doc(id); input_screen(d)) route_window_event(*d, e, typed);
                if (e.button == platform::MouseButton::Left) let_go(0);
                continue;
            }
            case platform::EventType::MouseScroll: {
                if ((gate & JAGE_INPUT_GATE_MOUSE_BUTTONS) != 0) continue;
                float x = 0, y = 0;
                if (viewed_position(window, x, y)) {
                    if (Doc* taker = pointer_taker(x, y, 0); taker != nullptr) route_window_event(*taker, e, typed);
                    else for (const std::uint64_t id : s.frame_order) if (Doc* d = doc(id); input_screen(d)) route_window_event(*d, e, typed);
                }
                continue;
            }
            case platform::EventType::KeyDown: case platform::EventType::KeyUp:
                if ((gate & JAGE_INPUT_GATE_KEYS) != 0) continue;
                if (Doc* taker = keyboard_taker(); taker != nullptr) route_window_event(*taker, e, typed);
                continue;
            default: break;
        }
        for (const std::uint64_t id : s.frame_order)
            if (Doc* d = doc(id); input_screen(d) || (panel_input(d) && (e.type == platform::EventType::MouseMove || e.type == platform::EventType::MouseLeave)))
                route_window_event(*d, e, typed);
    }
    route_navigation(dt, lost);
    // a touch the system took away without an event (input suspended) is cancelled
    const auto fingers = platform::touches();
    for (Owner& o : s.owners) {
        if (!o.held || o.ending || o.pointer == 0) continue;
        if (std::any_of(fingers.begin(), fingers.end(), [&](const platform::TouchPoint& t) { return t.window == window && t.id + 1u == o.pointer; })) continue;
        o.held = false;
        if (o.cancelled) continue;
        if (holds(o.doc)) doc(o.doc)->doc->pointer_cancel(o.pointer);
        else if (o.doc == kEveryDocument) for (const std::uint64_t id : s.frame_order) if (Doc* d = doc(id); screen(d)) d->doc->pointer_cancel(o.pointer);
    }
    if (!platform::mouse_down(platform::MouseButton::Left)) let_go(0);
    for (const std::uint64_t id : s.frame_order) {
        Doc* d = doc(id);
        if (!input_screen(d) && !panel_input(d)) continue;
        // a document that has not seen the pointer yet (a screen opened under a resting mouse) takes it where it stands
        if (float x = 0, y = 0; d->last_x == kNoPointer && !platform::cursor_captured(window) && viewed_position(window, x, y)) {
            platform::Event rest;
            rest.type = platform::EventType::MouseMove;
            rest.x = x; rest.y = y;
            rest.pointer_kind = platform::PointerKind::Mouse;
            rest.pressure = platform::mouse_down(platform::MouseButton::Left) ? 1.0f : 0.0f;
            route_window_event(*d, rest, typed);
        }
    }
    if (!typed.empty() && (host().input_gate.load(std::memory_order_relaxed) & JAGE_INPUT_GATE_KEYS) == 0) {
        if (Doc* taker = keyboard_taker(); taker != nullptr) taker->doc->text_input(typed);
    }
}

// ---- documents ----

// a document without terms of its own follows the project's localisation while the project has terms, and again after a reload
void follow_project_localization(Doc& d) {
    if (d.loc) return;
    const std::uint64_t loads = project_localization_loads();
    if (d.project_loads == loads) return;
    d.project_loads = loads;
    std::shared_ptr<text::LocalizationManager> project = project_localization();
    d.doc->set_localization(project->sources().empty() ? nullptr : std::move(project));
}

std::uint64_t doc_create(float width, float height) {
    State& s = state();
    ui::Element::destroy_hook = &on_destroy;
    auto d = std::make_unique<Doc>();
    d->id = s.next_doc++;
    d->sequence = d->id;
    d->doc = std::make_unique<ui::Document>();
    d->doc->share_warned_issues(s.warned_issues);
    s.panels.emplace(d->doc.get(), d.get());
    d->doc->set_focus_visible(s.focus_visible);
    d->doc->set_window(host().window);
    d->data = std::make_shared<ui::JsonSource>(core::json::Value(core::json::Object{}));
    d->source = std::make_shared<DocumentSource>(d->id, d->data);
    d->doc->set_data_source(d->source);
    d->doc->set_localized_asset_resolver(bindings_localized_asset_resolver());
    follow_project_localization(*d);
    d->width = width;
    d->height = height;
    adopt_root(*d);
    layout_size(*d);
    const std::uint64_t id = d->id;
    s.docs.emplace(id, std::move(d));
    sort_documents();
    return id;
}
void doc_destroy(std::uint64_t id) {
    State& s = state();
    const auto it = s.docs.find(id);
    if (it == s.docs.end()) return;
    std::unique_ptr<Doc> d = std::move(it->second);
    s.docs.erase(it);
    if (d->surface) {
        for (auto& owner : s.owners) if (owner.doc == id) owner.cancelled = true;
        for (auto& held : s.hand) if (held == id) held = 0;
        if (s.panel_focus == id) s.panel_focus = 0;
    }
    sort_documents();
    s.roots.erase(&d->doc->root());
    if (s.dispatching > 0) {
        d->closed = true;
        s.closed.push_back(std::move(d));
        return;
    }
    const ui::Document* panel = d->doc.get();
    d->doc.reset();
    s.panels.erase(panel);
}
std::uint64_t doc_root(std::uint64_t id) {
    Doc* d = doc(id);
    return d != nullptr ? handle_of(&d->doc->root()) : 0;
}
std::uint64_t doc_of_element(std::uint64_t e) {
    Doc* d = doc_of(element(e));
    return d != nullptr ? d->id : 0;
}
}  // namespace

bool ui_bind_component(std::uint64_t document, std::string_view path, ecs::World& world, ecs::Entity entity,
                       ecs::TypeId component, std::string_view field, bool writable) {
    Doc* d = doc(document);
    return d != nullptr && d->source->bind(path, world, entity, component, field, writable);
}

bool ui_unbind_component(std::uint64_t document, std::string_view path) {
    Doc* d = doc(document);
    return d != nullptr && d->source->unbind(path);
}

void ui_component_bindings_world_destroyed(ecs::World& world) {
    const auto lock = lock_services_waiting();
    for (auto& [id, document] : state().docs) {
        (void)id;
        document->source->world_destroyed(world);
    }
}

std::string style_src_path(std::string_view folder, std::string_view src) {
    const std::string relative = src.starts_with("asset:") ? std::string(src.substr(6)) : folder.empty() ? std::string(src) : std::string(folder) + "/" + std::string(src);
    std::vector<std::string> parts;
    for (std::size_t at = 0; at <= relative.size();) {
        const std::size_t end = std::min(relative.find('/', at), relative.size());
        const std::string_view part = std::string_view(relative).substr(at, end - at);
        if (part == "..") { if (!parts.empty()) parts.pop_back(); }
        else if (!part.empty() && part != ".") parts.emplace_back(part);
        at = end + 1;
    }
    std::string path;
    for (const std::string& part : parts) path += (path.empty() ? "" : "/") + part;
    return path;
}

namespace {

std::int32_t doc_load(std::uint64_t id, const char* markup, std::uint32_t n) {
    Doc* d = doc(id);
    if (d == nullptr) return 0;
    ui::Element* old_root = &d->doc->root();
    const std::string fallback = "doc#" + std::to_string(id);
    const std::string_view doc_name = !d->name.empty() ? std::string_view(d->name) : std::string_view(fallback);
    // a <Style src> is a path below assets relative to the markup's folder (its name), read through the asset service
    const std::string folder = doc_name.find('/') != std::string_view::npos ? std::string(doc_name.substr(0, doc_name.rfind('/'))) : std::string();
    const ui::FileResolver resolver = [&folder](std::string_view src, std::string& out) {
        const std::string path = style_src_path(folder, src);
        std::vector<std::uint8_t> bytes;
        if (!asset_read_by_path(path, bytes, nullptr)) return false;
        const std::size_t sheet_slash = path.rfind('/');
        out = ui::resolve_stylesheet_urls(std::string_view(reinterpret_cast<const char*>(bytes.data()), bytes.size()), sheet_slash == std::string::npos ? std::string_view() : std::string_view(path).substr(0, sheet_slash));
        return true;
    };
    const bool ok = d->doc->load_markup(view(markup, n), doc_name, resolver);
    if (ok) state().roots.erase(old_root);
    adopt_root(*d);
    return ok ? 1 : 0;
}
void doc_set_name(std::uint64_t id, const char* name, std::uint32_t length) {
    Doc* d = doc(id);
    if (d == nullptr) return;
    d->name = std::string(view(name, length));
    d->doc->set_name(d->name);
}
std::int32_t doc_add_style(std::uint64_t id, const char* uss, std::uint32_t n, const char* name, std::uint32_t name_n) {
    Doc* d = doc(id);
    if (d == nullptr) return 0;
    const std::string_view sheet_uss = view(uss, n), sheet_name = view(name, name_n);
    if (sheet_name == "theme#sounds") {
        if (sheet_uss.empty()) { (void)d->doc->remove_stylesheet(sheet_name); return 1; }
        return d->doc->replace_stylesheet(sheet_name, sheet_uss) ? 1 : 0;
    }
    (void)d->doc->add_stylesheet(sheet_uss, sheet_name);
    return 1;
}
std::int32_t doc_replace_style(std::uint64_t id, const char* name, std::uint32_t name_n, const char* uss, std::uint32_t n) {
    Doc* d = doc(id);
    if (d == nullptr) return 0;
    return d->doc->replace_stylesheet(view(name, name_n), view(uss, n)) ? 1 : 0;
}
std::uint32_t doc_remove_style(std::uint64_t id, const char* name, std::uint32_t name_n) {
    Doc* d = doc(id);
    if (d == nullptr) return 0;
    return static_cast<std::uint32_t>(d->doc->remove_stylesheet(view(name, name_n)));
}
std::uint32_t doc_issues(scripting::TextOutput out, std::uint64_t id) {
    Doc* d = doc(id);
    if (d == nullptr) return 0;
    std::string text;
    for (const ui::DocumentIssue& i : d->doc->issues()) text += i.source + ":" + std::to_string(i.line) + ": " + i.message + "\n";
    return copy_out(text, out);
}
void doc_set_size(std::uint64_t id, float w, float h) {
    if (Doc* d = doc(id)) { d->width = w; d->height = h; layout_size(*d); }
}
void doc_set_panel(std::uint64_t id, const JageUiPanel* p) {
    Doc* d = doc(id);
    if (d == nullptr || p == nullptr) return;
    const JageUiPanel& old = d->panel;
    const bool moved = old.target_texture != p->target_texture;
    if (moved || old.clear != p->clear ||
        (p->clear && (old.clear_r != p->clear_r || old.clear_g != p->clear_g || old.clear_b != p->clear_b || old.clear_a != p->clear_a))) {
        d->changed = true;
        d->inputs.clear();
    }
    d->panel = *p;
    if (moved) collect_targets(state());
    layout_size(*d);
}
void doc_panel(std::uint64_t id, JageUiPanel* out) {
    Doc* d = doc(id);
    if (d == nullptr || out == nullptr) return;
    *out = d->panel;
    float w = 0, h = 0;
    target_size(*d, w, h);
    out->scale = panel_scale(d->panel, w, h);
}
std::int32_t doc_update(std::uint64_t id, float dt) {
    Doc* d = doc(id);
    if (d == nullptr) return 0;
    ensure_measure(*d);
    layout_size(*d);
    follow_project_localization(*d);
    return d->update(dt) ? 1 : 0;
}
std::int32_t doc_all_text_drawn(std::uint64_t id) {
    const Doc* d = doc(id);
    if (!d || d->changed || d->waiting || d->doc->paint_dirty()) return 0;
    const auto& root = d->doc->root().style();
    if (root.display == ui::Display::None || root.visibility == ui::Visibility::Hidden) return 0;
    if (!screen(d)) {
        gate();
        const auto* renderer = host().renderer;
        if (!renderer || state().canvas_device != host().device || d->target_revision == 0 ||
            d->target_revision != renderer->drawable_texture_revision(d->panel.target_texture)) return 0;
    }
    return 1;
}
void doc_pointer_id(std::uint64_t id, const JageUiEvent* ev, std::uint32_t pointer) {
    Doc* d = doc(id);
    if (d == nullptr || ev == nullptr) return;
    ui::PointerEvent pe;
    pe.pointer_id = pointer;
    pe.x = ev->panel_x;
    pe.y = ev->panel_y;
    pe.button = ev->button == 0 ? ui::PointerButton::Left : ev->button == 1 ? ui::PointerButton::Right : ev->button == 2 ? ui::PointerButton::Middle : ui::PointerButton::None;
    pe.wheel_x = ev->wheel_x;
    pe.wheel_y = ev->wheel_y;
    pe.clicks = ev->clicks != 0 ? static_cast<int>(ev->clicks) : 1;
    pe.shift = (ev->modifiers & JAGE_MOD_SHIFT) != 0;
    pe.ctrl = (ev->modifiers & JAGE_MOD_CONTROL) != 0;
    pe.alt = (ev->modifiers & JAGE_MOD_ALT) != 0;
    pe.touch = (ev->modifiers & JAGE_MOD_TOUCH) != 0;
    pe.pressure = ev->pressure;
    pe.radius = ev->radius;
    pe.tilt_x = ev->tilt_x;
    pe.tilt_y = ev->tilt_y;
    pe.pointer_type = ev->pointer_type <= JAGE_POINTER_PEN ? static_cast<ui::PointerType>(ev->pointer_type) : ui::PointerType::Mouse;
    if (pe.touch && pe.pointer_type == ui::PointerType::Mouse) pe.pointer_type = ui::PointerType::Touch;
    pe.eraser = (ev->pointer_flags & JAGE_POINTER_ERASER) != 0;
    pe.barrel = (ev->pointer_flags & JAGE_POINTER_BARREL) != 0;
    pe.upper = (ev->pointer_flags & JAGE_POINTER_UPPER) != 0;
    pe.turn = ev->turn;
    switch (ev->kind) {
        case JAGE_UI_POINTER_DOWN: d->doc->pointer_down(pe); break;
        case JAGE_UI_POINTER_UP: d->doc->pointer_up(pe); break;
        case JAGE_UI_POINTER_MOVE: d->doc->pointer_move(pe); break;
        case JAGE_UI_WHEEL: d->doc->pointer_wheel(pe); break;
        case JAGE_UI_POINTER_CANCEL: d->doc->pointer_cancel(pointer); break;
        default: break;
    }
}
void doc_pointer(std::uint64_t id, const JageUiEvent* ev) { doc_pointer_id(id, ev, 0); }
void doc_key_event(std::uint64_t id, std::uint32_t key, std::uint32_t mods, std::int32_t down, std::int32_t repeat) {
    Doc* d = doc(id);
    if (d == nullptr) return;
    ui::KeyEvent e{ui_key(key), (mods & JAGE_MOD_SHIFT) != 0, (mods & JAGE_MOD_CONTROL) != 0, (mods & JAGE_MOD_ALT) != 0, repeat != 0};
    e.key_code = key;
    e.super = (mods & JAGE_MOD_SUPER) != 0;
    if (down != 0) d->doc->key_down(e); else d->doc->key_up(e);
}
void doc_key(std::uint64_t id, std::uint32_t key, std::uint32_t mods) { doc_key_event(id, key, mods, 1, 0); }
void doc_text(std::uint64_t id, const char* t, std::uint32_t n) {
    if (Doc* d = doc(id)) d->doc->text_input(view(t, n));
}
std::uint64_t doc_pick(std::uint64_t id, float x, float y) {
    Doc* d = doc(id);
    return d != nullptr ? handle_of(ui::pick(d->doc->root(), x, y)) : 0;
}
std::uint64_t doc_focused(std::uint64_t id) {
    Doc* d = doc(id);
    return d != nullptr ? handle_of(d->doc->focused()) : 0;
}
std::int32_t doc_set_data(std::uint64_t id, const char* json, std::uint32_t n) {
    Doc* d = doc(id);
    if (d == nullptr) return 0;
    core::json::Value v;
    core::json::ParseError error;
    if (!core::json::parse(view(json, n), v, error)) {
        core::emit(core::Severity::Error, "script-ui", "bound data: " + error.message);
        return 0;
    }
    d->data->replace(std::move(v));
    return 1;
}
std::int32_t doc_set_value(std::uint64_t id, const char* path, std::uint32_t pn, const char* json, std::uint32_t n) {
    Doc* d = doc(id);
    if (d == nullptr) return 0;
    core::json::Value v;
    core::json::ParseError error;
    if (!core::json::parse(view(json, n), v, error)) return 0;
    return d->source->set(view(path, pn), v) ? 1 : 0;
}
std::int32_t doc_bind_component(std::uint64_t id, const char* path, std::uint32_t path_length, JageWorld* world,
                                std::uint64_t entity, std::uint64_t component, const char* field,
                                std::uint32_t field_length, std::int32_t writable) {
    if (world == nullptr) return 0;
    return ui_bind_component(id, view(path, path_length), scripting::world_of(world), ecs::Entity::from_id(entity), component,
                             view(field, field_length), writable != 0) ? 1 : 0;
}
std::int32_t doc_unbind_component(std::uint64_t id, const char* path, std::uint32_t path_length) {
    return ui_unbind_component(id, view(path, path_length)) ? 1 : 0;
}
std::uint32_t doc_data(scripting::TextOutput out, std::uint64_t id) {
    Doc* d = doc(id);
    return d != nullptr ? copy_out(core::json::write_line(d->data->root()), out) : 0;
}
std::int32_t doc_set_language(std::uint64_t id, const char* source, std::uint32_t sn, const char* lang, std::uint32_t ln) {
    Doc* d = doc(id);
    if (d == nullptr) return 0;
    if (!d->loc || (sn != 0)) {
        auto manager = std::make_shared<text::LocalizationManager>();
        if (sn != 0) {
            // a relative folder is the project's, as in a built player, whose working folder is not its content
            const std::string folder(view(source, sn));
            if (!platform::is_absolute(folder) && !inside_project_folder(folder)) {
                core::emit(core::Severity::Error, "script-ui", "localisation source " + folder + " leaves the project folder");
                return 0;
            }
            const std::string path = platform::is_absolute(folder) ? folder : platform::join(project_folder(), folder);
            auto src = std::make_shared<text::LocalizationSource>();
            std::string error;
            if (!src->load(path, error)) {
                core::emit(core::Severity::Error, "script-ui", "localisation source " + folder + ": " + error);
                return 0;
            }
            manager->add_source(std::move(src));
        } else {
            const std::shared_ptr<text::LocalizationManager> project = project_localization();
            for (const std::shared_ptr<text::LocalizationSource>& src : project->sources()) manager->add_source(src);
        }
        d->loc = std::move(manager);
        d->doc->set_localization(d->loc);
    }
    if (ln != 0 && !d->loc->set_language(view(lang, ln))) return 0;
    d->doc->pull_localization();
    return 1;
}
std::int32_t doc_render(std::uint64_t id, std::uint8_t* rgba, std::uint32_t w, std::uint32_t h) {
    Doc* d = doc(id);
    if (d == nullptr || rgba == nullptr || host().device == nullptr) return 0;
    gate();
    ensure_measure(*d);
    std::vector<std::uint8_t> pixels;
    std::string error;
    const bool shared = ensure_device_textures();
    const ui::Color clear = ui::Color::rgba(d->panel.clear_r, d->panel.clear_g, d->panel.clear_b, d->panel.clear != 0 ? d->panel.clear_a : 0.0f);
    auto upload = [&](ui::CanvasRenderer& r) {
        auto image = [&](std::string_view src) {
            ui::TextureRef ref;
            if (!state().images->resolve(src, ref, nullptr)) return;
            if (ref.key == 0) return;
            if (is_render_texture(ref.key)) {
                if (state().textures) state().textures->forget(ref.key);
                state().copied.erase(ref.key);
                r.set_external_image(ref.key, render_texture_handle(ref.key));
                return;
            }
            // a runtime texture a paint draws in place takes its new pixels there, as in a paint
            if (RuntimePixels rp; shared && state().copied.contains(ref.key) && runtime_texture_pixels(ref.key, rp)) {
                const InPlaceCopied now{texture_version(ref.key), rp.width, rp.height};
                if (!(state().copied[ref.key] == now) && state().textures->stage_copy(ref.key, rp.width, rp.height, rp.bytes(), rp.rgba_float)) state().copied[ref.key] = now;
                return;
            }
            ui::ImagePixels px;
            if (!state().images->resolve(src, ref, &px) || px.rgba.empty()) return;
            const std::uint64_t drawn = state().images->version(ref.key);
            const auto held = d->uploaded.find(ref.key);
            if (!shared || (held != d->uploaded.end() && held->second == drawn)) { r.register_image(ref.key, px.width, px.height, px.rgba); return; }
            r.update_image(ref.key, px.width, px.height, px.rgba);  // new content under the key the device's textures hold
            d->uploaded[ref.key] = drawn;
        };
        d->doc->root().visit([&](ui::Element& e) {
            if (e.type() == "Image") image(ui::image_source(e));
            image(e.style().background_image);
        });
        for (const std::uint64_t texture : state().painted) image(TextureSource(texture).view());
    };
    state().painted.clear();
    state().images->set_inline(true);  // a picture has its images
    d->changed = true;
    const bool rendered = ui::render_document_to_image(*host().device, *d->doc, *d->painter, w, h, pixels, error, clear, upload, 1, shared ? state().textures : nullptr);
    state().images->set_inline(jage::scripting::host_clock() >= 0);
    if (!rendered) {
        core::emit(core::Severity::Error, "script-ui", "render: " + error);
        return 0;
    }
    if (screen(d)) {
        d->changed = false;
        d->waiting = d->painter->texts_waiting() != 0;
    }
    std::memcpy(rgba, pixels.data(), std::min<std::size_t>(pixels.size(), static_cast<std::size_t>(w) * h * 4));
    layout_size(*d);
    return 1;
}

// ---- elements ----

std::uint64_t el_create(const char* type, std::uint32_t n) {
    ui::Element::destroy_hook = &on_destroy;
    const std::string_view t = view(type, n);
    if (ui::element_type_info(t) == nullptr) {
        core::emit(core::Severity::Error, "script-ui", "no control type " + std::string(t) + " (jage ui types)");
        return 0;
    }
    ui::ElementPtr e = ui::make_element(t);
    ui::Element* raw = e.get();
    const std::uint64_t h = handle_of(raw);
    slot(h)->owned = std::move(e);
    return h;
}
void el_release(std::uint64_t h) {
    Slot* sl = slot(h);
    if (sl == nullptr) return;
    sl->user = nullptr;
    if (sl->owned) sl->owned.reset();  // the destroy hook frees the slot and those of the subtree
}
std::int32_t el_alive(std::uint64_t h) { return element(h) != nullptr ? 1 : 0; }
void el_set_user(std::uint64_t h, void* user) { if (Slot* sl = slot(h)) sl->user = user; }
void* el_user(std::uint64_t h) { Slot* sl = slot(h); return sl != nullptr ? sl->user : nullptr; }
std::uint32_t el_type(scripting::TextOutput out, std::uint64_t h) { ui::Element* e = live_element("ui_element_type", h); return e != nullptr ? copy_out(e->type(), out) : 0; }
std::uint64_t el_parent(std::uint64_t h) { ui::Element* e = live_element("ui_element_parent", h); return e != nullptr ? handle_of(e->parent()) : 0; }
std::uint32_t el_child_count(std::uint64_t h) { ui::Element* e = live_element("ui_element_child_count", h); return e != nullptr ? static_cast<std::uint32_t>(e->child_count()) : 0; }
std::uint64_t el_child(std::uint64_t h, std::uint32_t i) { ui::Element* e = live_element("ui_element_child", h); return e != nullptr ? handle_of(e->child(i)) : 0; }
std::uint32_t el_index(std::uint64_t h) { ui::Element* e = live_element("ui_element_index", h); return e != nullptr && e->parent() != nullptr ? static_cast<std::uint32_t>(e->index_in_parent()) : 0; }

// Takes an element out of wherever it is: its slot's ownership or its parent.
ui::ElementPtr take(Slot& sl) {
    if (sl.owned) return std::move(sl.owned);
    ui::Element* e = sl.element;
    ui::Element* parent = e->parent();
    if (parent == nullptr) return nullptr;  // a document root
    return parent->remove(e);
}

std::int32_t el_insert(std::uint64_t parent_h, std::uint32_t index, std::uint64_t child_h) {
    ui::Element* parent = live_element("ui_element_insert", parent_h);
    Slot* sl = live_slot("ui_element_insert", child_h);
    if (parent == nullptr || sl == nullptr) return 0;
    for (ui::Element* p = parent; p != nullptr; p = p->parent()) if (p == sl->element) return 0;
    if (sl->element->parent() != nullptr) return parent->move(index, *sl->element) ? 1 : 0;
    ui::ElementPtr e = take(*sl);
    if (!e) return 0;
    if (index == 0xFFFFFFFFu || index >= parent->child_count()) parent->add(std::move(e));
    else parent->insert(index, std::move(e));
    return 1;
}
void el_remove(std::uint64_t h) {
    Slot* sl = live_slot("ui_element_remove", h);
    if (sl == nullptr || sl->owned || sl->element->parent() == nullptr) return;
    ui::ElementPtr out = take(*sl);
    if (Slot* current = slot(h)) current->owned = std::move(out);
}
void el_clear(std::uint64_t h) {
    ui::Element* e = live_element("ui_element_clear", h);
    if (e == nullptr) return;
    State& s = state();
    std::vector<ui::Element*> kids;
    for (const ui::ElementPtr& c : e->children()) kids.push_back(c.get());
    // a child is kept, detached, when a script holds it or any element below it; the others go with their subtrees
    const auto held = [&s](ui::Element& c) {
        bool any = false;
        c.visit([&](ui::Element& d) {
            const auto it = s.index.find(&d);
            if (it != s.index.end() && s.slots[it->second].user != nullptr) any = true;
        });
        return any;
    };
    for (ui::Element* c : kids) {
        const bool keep = held(*c);
        ui::ElementPtr out = e->remove(c);
        if (!keep) continue;
        if (Slot* sl = slot(handle_of(c))) sl->owned = std::move(out);
    }
}
std::uint32_t el_text(scripting::TextOutput out, std::uint64_t h) { ui::Element* e = live_element("ui_element_text", h); return e != nullptr ? copy_out(e->text(), out) : 0; }
void el_set_text(std::uint64_t h, const char* t, std::uint32_t n) { if (ui::Element* e = live_element("ui_element_set_text", h)) e->set_text(view(t, n)); }
std::uint32_t el_name(scripting::TextOutput out, std::uint64_t h) { ui::Element* e = live_element("ui_element_name", h); return e != nullptr ? copy_out(e->name(), out) : 0; }
void el_set_name(std::uint64_t h, const char* t, std::uint32_t n) { if (ui::Element* e = live_element("ui_element_set_name", h)) e->set_name(view(t, n)); }
std::int32_t el_has_class(std::uint64_t h, const char* c, std::uint32_t n) { ui::Element* e = live_element("ui_element_has_class", h); return e != nullptr && e->has_class(view(c, n)) ? 1 : 0; }
void el_set_class(std::uint64_t h, const char* c, std::uint32_t n, std::int32_t on) { if (ui::Element* e = live_element("ui_element_set_class", h)) e->toggle_class(view(c, n), on != 0); }
std::uint32_t el_classes(scripting::TextOutput out, std::uint64_t h) {
    ui::Element* e = live_element("ui_element_classes", h);
    if (e == nullptr) return 0;
    std::string text;
    for (const std::string& c : e->classes()) { if (!text.empty()) text += ' '; text += c; }
    return copy_out(text, out);
}
void el_set_style(std::uint64_t h, const char* p, std::uint32_t pn, const char* v, std::uint32_t vn) {
    ui::Element* e = live_element("ui_element_set_style", h);
    if (e == nullptr) return;
    if (vn == 0) { e->remove_inline_property(view(p, pn)); return; }
    if (view(p, pn) == "password-mask") {
        ui::ComputedStyle probe;
        if (!ui::apply_declaration(probe, "password-mask", view(v, vn), probe)) {  // refused: the field keeps its glyph, the author hears why
            std::string_view value = view(v, vn);
            if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front()) value = value.substr(1, value.size() - 2);
            char code[16];
            std::snprintf(code, sizeof code, "U+%04X", static_cast<unsigned>(jage::text::utf8_first(value)));
            core::emit(core::Severity::Warning, "script-ui", "MaskChar " + std::string(code) + " of TextField '" + (e->name().empty() ? std::string("(unnamed)") : e->name()) + "' is refused: a mask is one visible character that does not join a copy of itself");
            return;
        }
    }
    e->set_inline_property(view(p, pn), view(v, vn));
}
// The declaration in force of a property, a shorthand's part included; a colour in a form C# reads: rgb(), rgba() or two hex digits a channel.
std::uint32_t el_inline_style(scripting::TextOutput out, std::uint64_t h, const char* p, std::uint32_t pn) {
    ui::Element* e = live_element("ui_element_inline_style", h);
    if (e == nullptr) return h != 0 ? JAGE_UI_RELEASED_ELEMENT : 0xFFFFFFFFu;
    const std::string_view property = view(p, pn), value = ui::declared_value(e->inline_style(), property);
    if (value.data() == nullptr) return 0xFFFFFFFFu;
    ui::Color color;
    if ((property.ends_with("color") || property == "tint") && !value.starts_with("rgb") && ui::parse_color(value, color)) return copy_out(ui::color_text(color), out);
    return copy_out(value, out);
}
std::uint32_t el_custom_style(scripting::TextOutput out, std::uint64_t h, const char* p, std::uint32_t pn) {
    ui::Element* e = live_element("ui_element_custom_style", h);
    if (e == nullptr) return h != 0 ? JAGE_UI_RELEASED_ELEMENT : 0xFFFFFFFFu;
    std::string_view value;
    if (!e->custom_style().try_get(view(p, pn), value)) return 0xFFFFFFFFu;
    return copy_out(value, out);
}
void el_style(std::uint64_t h, JageUiStyle* out) {
    ui::Element* e = live_element("ui_element_style", h);
    if (e == nullptr || out == nullptr) return;
    const ui::ComputedStyle& s = e->style();
    *out = JageUiStyle{static_cast<std::uint32_t>(s.display), static_cast<std::uint32_t>(s.visibility), static_cast<std::uint32_t>(s.position), static_cast<std::uint32_t>(s.overflow),
                       s.opacity, s.font_size, s.color.r, s.color.g, s.color.b, s.color.a, s.background_color.r, s.background_color.g, s.background_color.b, s.background_color.a,
                       s.border_width[0], s.border_width[1], s.border_width[2], s.border_width[3], s.border_color[0].r, s.border_color[0].g, s.border_color[0].b, s.border_color[0].a,
                       s.rotate, s.scale_x, s.scale_y, s.padding[0], s.padding[1], s.padding[2], s.padding[3],
                       e->box().margin[0], e->box().margin[1], e->box().margin[2], e->box().margin[3],
                       s.border_color[1].r, s.border_color[1].g, s.border_color[1].b, s.border_color[1].a, s.border_color[2].r, s.border_color[2].g, s.border_color[2].b, s.border_color[2].a,
                       s.border_color[3].r, s.border_color[3].g, s.border_color[3].b, s.border_color[3].a};
}
std::uint32_t el_background(scripting::TextOutput out, std::uint64_t h) {
    ui::Element* e = live_element("ui_element_background", h);
    return e == nullptr ? 0 : copy_out(e->style().background_image, out);
}
std::int32_t el_state(std::uint64_t h, std::uint32_t which) {
    ui::Element* e = live_element("ui_element_state", h);
    if (e == nullptr) return 0;
    switch (which) {
        case JAGE_UI_STATE_ENABLED: return e->enabled() ? 1 : 0;
        case JAGE_UI_STATE_FOCUSABLE: return e->focusable() ? 1 : 0;
        case JAGE_UI_STATE_PICKING: return e->picking() ? 1 : 0;
        case JAGE_UI_STATE_CHECKED: return e->checked() ? 1 : 0;
        case JAGE_UI_STATE_ENABLED_IN_TREE: for (ui::Element* p = e; p != nullptr; p = p->parent()) if (!p->enabled()) return 0; return 1;
        case JAGE_UI_STATE_HOVERED: return e->has_pseudo(ui::Pseudo::Hover) ? 1 : 0;
        case JAGE_UI_STATE_FOCUSED: return e->has_pseudo(ui::Pseudo::Focus) ? 1 : 0;
        case JAGE_UI_STATE_VISIBLE:
            for (ui::Element* p = e; p != nullptr; p = p->parent()) if (p->style().display == ui::Display::None) return 0;
            return e->style().visibility == ui::Visibility::Visible ? 1 : 0;
        default: return 0;
    }
}
void el_set_state(std::uint64_t h, std::uint32_t which, std::int32_t on) {
    ui::Element* e = live_element("ui_element_set_state", h);
    if (e == nullptr) return;
    switch (which) {
        case JAGE_UI_STATE_ENABLED: e->set_enabled(on != 0); break;
        case JAGE_UI_STATE_FOCUSABLE: e->set_focusable(on != 0); break;
        case JAGE_UI_STATE_PICKING: e->set_picking(on != 0); break;
        case JAGE_UI_STATE_CHECKED: e->set_checked(on != 0); break;
        default: break;
    }
}
std::uint32_t el_attribute(scripting::TextOutput out, std::uint64_t h, const char* k, std::uint32_t kn) {
    ui::Element* e = live_element("ui_element_attribute", h);
    if (e == nullptr) return h != 0 ? JAGE_UI_RELEASED_ELEMENT : 0xFFFFFFFFu;
    const std::string_view key = view(k, kn);
    if (e->password_protected() && (key == "text" || key == "label")) return copy_out(std::string_view(), out);  // the authored text of a password field is no reader of it
    const auto it = e->attributes().find(key);
    return it != e->attributes().end() ? copy_out(it->second, out) : 0xFFFFFFFFu;
}
void el_mark_field_wrapper(std::uint64_t h) { if (ui::Element* e = live_element("ui_element_mark_field_wrapper", h)) e->mark_field_wrapper(); }
void el_set_attribute(std::uint64_t h, const char* k, std::uint32_t kn, const char* v, std::uint32_t vn) {
    ui::Element* e = live_element("ui_element_set_attribute", h);
    if (e == nullptr) return;
    e->set_attribute(view(k, kn), view(v, vn));
    // a control's setting lays the document out again (no restyle); a data- attribute is the game's own
    if (!view(k, kn).starts_with("data-")) e->mark_layout_dirty();
}
// a list's and a dropdown's value is its chosen line
double value_of(const ui::Element& e) { return e.type() == "ListView" || e.type() == "Dropdown" ? static_cast<double>(e.selected_index()) : e.value(); }
double el_value(std::uint64_t h) { ui::Element* e = live_element("ui_element_value", h); return e != nullptr ? value_of(*e) : 0.0; }
void el_set_value(std::uint64_t h, double v, std::int32_t notify) {
    ui::Element* e = live_element("ui_element_set_value", h);
    if (e == nullptr) return;
    const auto& attrs = e->attributes();
    if (const auto lo = attrs.find("low"); lo != attrs.end()) v = std::max(v, std::strtod(lo->second.c_str(), nullptr));
    if (const auto hi = attrs.find("high"); hi != attrs.end()) v = std::min(v, std::strtod(hi->second.c_str(), nullptr));
    if (e->type() == "Dropdown") {
        const std::size_t index = core::saturate_cast<std::size_t>(v);
        if (e->selected_index() == index) return;
        e->set_selected_index(index);
        v = value_of(*e);
    } else {
        if (e->value() == v) return;
        e->set_value(v);
    }
    if (notify == 0) return;
    if (Doc* d = doc_of(e)) d->doc->push_bindings();
    JageUiEvent ev{};
    ev.value = v;
    send(*e, JAGE_UI_CHANGE, ev);
}
void el_layout(std::uint64_t h, JageUiLayout* out) {
    ui::Element* e = live_element("ui_element_layout", h);
    if (e == nullptr || out == nullptr) return;
    const ui::LayoutBox& b = e->box();
    const ui::ComputedStyle& s = e->style();
    *out = JageUiLayout{b.rect.x, b.rect.y, b.rect.width, b.rect.height, b.world.x, b.world.y, b.world.width, b.world.height,
                        s.padding[3] + s.border_width[3], s.padding[0] + s.border_width[0], std::max(0.0f, b.rect.width - s.horizontal_padding_border()),
                        std::max(0.0f, b.rect.height - s.vertical_padding_border()), b.content_width, b.content_height, b.scroll_x, b.scroll_y};
    if (Doc* d = e->virtual_list() ? doc_of(e) : nullptr) out->scroll_y = d->doc->list_scroll_offset(*e);
}
// the measure a layout takes for a text leaf, with another text: a detached element measures in the default style
void el_measure_text(std::uint64_t h, const char* t, std::uint32_t n, float max_width, float* out) {
    if (out == nullptr) return;
    out[0] = out[1] = 0;
    ui::Element* e = live_element("ui_element_measure_text", h);
    if (e == nullptr) return;
    const std::string_view text = view(t, n);
    if (text.empty() && e->type() != "TextField") return;
    Doc* d = doc_of(e);
    if (d != nullptr) ensure_measure(*d);
    State& s = state();
    if (d == nullptr && !s.detached) s.detached = std::make_unique<ui::Painter>(fonts(), &s.text_scratch);
    ui::TextStyle& st = s.text_style;
    (d != nullptr ? *d->painter : *s.detached).text_style_of(*e, std::max(0.0f, max_width), st);
    float w = 0, height = 0, baseline = 0;
    ui::measure_text(text, st, *fonts(), state().text_scratch, w, height, baseline);
    const float grid = d != nullptr ? d->doc->pixel_grid() : 0.0f;
    if (grid > 0) { w = std::ceil(w * grid) / grid; height = std::ceil(height * grid) / grid; }
    out[0] = w;
    out[1] = height;
}
void clamp_scroll(ui::Element& e, float x, float y) {
    ui::LayoutBox& b = e.box();
    const float max_y = std::max(0.0f, b.content_height - (b.rect.height - e.style().vertical_padding_border()));
    const float max_x = std::max(0.0f, b.content_width - (b.rect.width - e.style().horizontal_padding_border()));
    b.scroll_x = std::isfinite(x) ? std::clamp(x, 0.0f, max_x) : 0.0f;
    b.scroll_y = std::isfinite(y) ? std::clamp(y, 0.0f, max_y) : 0.0f;
    e.mark_layout_dirty();
}
void el_set_scroll(std::uint64_t h, float x, float y) {
    ui::Element* e = live_element("ui_element_set_scroll", h);
    if (e == nullptr) return;
    if (Doc* d = e->virtual_list() ? doc_of(e) : nullptr) { (void)d->doc->set_list_scroll_offset(*e, y); return; }
    clamp_scroll(*e, x, y);
}
std::uint64_t el_list_view(std::uint64_t h) {
    const ui::Element* e = live_element("ui_element_list_view", h);
    return e != nullptr && e->virtual_list() && e->follows_scroll_view() ? handle_of(ui::enclosing_scroll_view(*e)) : 0;
}
void el_scroll_to(std::uint64_t sv, std::uint64_t h) {
    ui::Element* view_e = live_element("ui_element_scroll_to", sv);
    ui::Element* e = live_element("ui_element_scroll_to", h);
    if (view_e == nullptr || e == nullptr) return;
    const ui::LayoutBox& vb = view_e->box();
    const float top = e->box().world.y - vb.world.y + vb.scroll_y, bottom = top + e->box().world.height;
    const float visible = vb.rect.height - view_e->style().vertical_padding_border();
    float y = vb.scroll_y;
    if (top < y) y = top;
    else if (bottom > y + visible) y = bottom - visible;
    clamp_scroll(*view_e, vb.scroll_x, y);
}
std::uint32_t el_query(std::uint64_t h, const char* sel, std::uint32_t n, std::uint64_t* out, std::uint32_t cap) {
    ui::Element* e = live_element("ui_element_query", h);
    if (e == nullptr) return 0;
    std::vector<ui::Element*> found;
    e->query(view(sel, n), found);
    for (std::size_t i = 0; i < found.size() && i < cap; ++i) if (out != nullptr) out[i] = handle_of(found[i]);
    return static_cast<std::uint32_t>(found.size());
}
void el_listen(std::uint64_t h, std::uint32_t mask) {
    Slot* sl = live_slot("ui_element_listen", h);
    if (sl == nullptr) return;
    ui::Element& e = *sl->element;
    sl->mask = mask;
    e.on_pointer_bubble = &send_pointer;
    e.on_key = &send_key;
    auto has = [&](std::uint32_t kind) { return (mask & (1u << kind)) != 0; };
    constexpr std::uint32_t kPointerKinds = (1u << JAGE_UI_CLICK) | (1u << JAGE_UI_ENTER) | (1u << JAGE_UI_LEAVE) | (1u << JAGE_UI_POINTER_DOWN) | (1u << JAGE_UI_POINTER_UP) | (1u << JAGE_UI_POINTER_MOVE) | (1u << JAGE_UI_WHEEL);
    e.set_pointer_listened((mask & kPointerKinds) != 0);
    if (has(JAGE_UI_CLICK)) e.on_click = [](ui::Element& x) { send(x, JAGE_UI_CLICK); };
    else e.on_click = nullptr;
    if (has(JAGE_UI_SUBMIT) || has(JAGE_UI_NAVIGATION_MOVE) || has(JAGE_UI_CANCEL)) e.on_navigation = &send_navigation; else e.on_navigation = nullptr;
    if (has(JAGE_UI_SUBMIT_TRICKLE) || has(JAGE_UI_NAVIGATION_MOVE_TRICKLE) || has(JAGE_UI_CANCEL_TRICKLE)) e.on_navigation_trickle = &send_navigation; else e.on_navigation_trickle = nullptr;
    if (has(JAGE_UI_GEOMETRY)) {
        if (!e.on_geometry_changed) e.geometry = e.box().rect;  // a change from here on, not since the last layout
        e.on_geometry_changed = [](ui::Element& x, const ui::Rect& from, const ui::Rect& to) {
            JageUiEvent ev{};
            ev.x = from.x;
            ev.y = from.y;
            ev.panel_x = from.width;
            ev.panel_y = from.height;
            ev.rect_x = to.x;
            ev.rect_y = to.y;
            ev.rect_width = to.width;
            ev.rect_height = to.height;
            send(x, JAGE_UI_GEOMETRY, ev);
        };
    } else e.on_geometry_changed = nullptr;
    if (has(JAGE_UI_CHANGE)) e.on_change = [](ui::Element& x) { JageUiEvent ev{}; ev.value = value_of(x); if (x.text_field()) { ev.text = reinterpret_cast<std::uintptr_t>(x.text().c_str()); ev.text_length = static_cast<std::uint32_t>(x.text().size()); } send(x, JAGE_UI_CHANGE, ev); };
    else e.on_change = nullptr;
    if (has(JAGE_UI_BIND_ROW)) e.on_bind_row = [&e](ui::Element& row, std::size_t index) {
        (void)handle_of(&row);
        JageUiEvent ev{};
        ev.value = static_cast<double>(index);
        send(e, JAGE_UI_BIND_ROW, ev);
    }; else e.on_bind_row = nullptr;
    if (has(JAGE_UI_CONFIRM)) e.on_confirm = [](ui::Element& x) { JageUiEvent ev{}; ev.value = x.value(); send(x, JAGE_UI_CONFIRM, ev); };
    else e.on_confirm = nullptr;
    if (has(JAGE_UI_FOCUS)) e.on_focus = [](ui::Element& x) { send(x, JAGE_UI_FOCUS); }; else e.on_focus = nullptr;
    if (has(JAGE_UI_BLUR)) e.on_blur = [](ui::Element& x) { send(x, JAGE_UI_BLUR); }; else e.on_blur = nullptr;
    if (has(JAGE_UI_ENTER) || has(JAGE_UI_LEAVE)) e.on_hover = [](ui::Element& x, bool in) { send(x, in ? JAGE_UI_ENTER : JAGE_UI_LEAVE); };
    else e.on_hover = nullptr;
    if (has(JAGE_UI_POINTER_CAPTURE_OUT)) e.on_pointer_capture_out = [](ui::Element& x, std::uint32_t pointer_id) { JageUiEvent ev{}; ev.value = static_cast<double>(pointer_id); send(x, JAGE_UI_POINTER_CAPTURE_OUT, ev); };
    else e.on_pointer_capture_out = nullptr;
    if (has(JAGE_UI_ATTACH_TO_PANEL)) e.on_attach_to_panel = [](ui::Element& x, ui::Document& panel) { send_panel(x, panel, JAGE_UI_ATTACH_TO_PANEL); };
    else e.on_attach_to_panel = nullptr;
    if (has(JAGE_UI_DETACH_FROM_PANEL)) e.on_detach_from_panel = [](ui::Element& x, ui::Document& panel) { send_panel(x, panel, JAGE_UI_DETACH_FROM_PANEL); };
    else e.on_detach_from_panel = nullptr;
    if (has(JAGE_UI_CUSTOM_STYLE_RESOLVED)) e.on_custom_style_resolved = [](ui::Element& x, const ui::CustomStyle&) { send(x, JAGE_UI_CUSTOM_STYLE_RESOLVED); };
    else e.on_custom_style_resolved = nullptr;
    if (has(JAGE_UI_TEXT)) e.on_text_changed = [](ui::Element& x) { JageUiEvent ev{}; ev.text = reinterpret_cast<std::uintptr_t>(x.text().c_str()); ev.text_length = static_cast<std::uint32_t>(x.text().size()); send(x, JAGE_UI_TEXT, ev); };
    else e.on_text_changed = nullptr;
    if (has(JAGE_UI_PAINT))
        e.on_paint = [](ui::Element& x, ui::DrawList& list, const ui::Rect& r) {
            JageUiEvent ev{};
            ev.draw_list = reinterpret_cast<std::uintptr_t>(&list);
            ev.rect_x = r.x;
            ev.rect_y = r.y;
            ev.rect_width = r.width;
            ev.rect_height = r.height;
            State& st = state();
            const ui::Rect saved = st.paint_box;
            const bool was = st.painting;
            st.paint_box = x.box().world;  // the rect the painter drew the element's box at
            st.painting = true;
            send(x, JAGE_UI_PAINT, ev);
            st.paint_box = saved;
            st.painting = was;
        };
    else e.on_paint = nullptr;
}
void el_focus(std::uint64_t h) {
    ui::Element* e = live_element("ui_element_focus", h);
    if (Doc* d = doc_of(e)) d->doc->focus(e);
}
void el_blur(std::uint64_t h) {
    ui::Element* e = live_element("ui_element_blur", h);
    if (Doc* d = doc_of(e)) d->doc->blur(*e);
}
std::int32_t el_capture(std::uint64_t h, std::uint32_t pointer, std::int32_t capture) {
    ui::Element* e = live_element("ui_element_capture_pointer", h);
    Doc* d = doc_of(e);
    if (d == nullptr) return 0;
    if (capture != 0) return d->doc->capture_pointer(*e, pointer) ? 1 : 0;
    d->doc->release_pointer(*e, pointer);
    return 1;
}
std::int32_t el_has_capture(std::uint64_t h, std::uint32_t pointer) {
    ui::Element* e = live_element("ui_element_has_pointer_capture", h);
    Doc* d = doc_of(e);
    return d != nullptr && d->doc->captured(pointer) == e ? 1 : 0;
}
std::int32_t el_convert(std::uint64_t from, std::uint64_t to, float x, float y, float* out) {
    if (out == nullptr || !std::isfinite(x) || !std::isfinite(y)) return 0;
    ui::Element* a = live_element("ui_element_convert_point", from);
    ui::Element* b = live_element("ui_element_convert_point", to);
    if ((from != 0 && a == nullptr) || (to != 0 && b == nullptr)) return 0;
    ui::Point result{x, y};
    if (a != nullptr && b != nullptr) { if (!a->change_coordinates_to(*b, result, result)) return 0; }
    else if (a != nullptr) result = a->local_to_world(result);
    else if (b != nullptr && !b->world_to_local(result, result)) return 0;
    out[0] = result.x; out[1] = result.y;
    return 1;
}
void el_listen_trickle(std::uint64_t h, std::uint32_t mask) {
    Slot* sl = live_slot("ui_element_listen_trickle", h);
    if (sl == nullptr) return;
    sl->trickle_mask = mask;
    sl->element->on_pointer_trickle = mask != 0 ? &send_pointer : nullptr;
    sl->element->on_key_trickle = mask != 0 ? &send_key : nullptr;
}
std::int32_t el_list_configure(std::uint64_t h, std::uint32_t count, float height) {
    ui::Element* e = live_element("ui_element_list_configure", h);
    return e != nullptr && e->configure_list(count, height) ? 1 : 0;
}
void el_list_info(std::uint64_t h, std::uint32_t* out, float* height) {
    const ui::Element* e = live_element("ui_element_list_info", h);
    const std::size_t count = e == nullptr ? 0 : e->virtual_list() ? e->item_count() : e->child_count();
    if (out != nullptr) { out[0] = static_cast<std::uint32_t>(count); out[1] = e != nullptr ? static_cast<std::uint32_t>(e->selected_index()) : 0; }
    if (height != nullptr) *height = e != nullptr ? e->fixed_row_height() : 0;
}
void el_list_refresh(std::uint64_t h) { if (ui::Element* e = live_element("ui_element_list_refresh", h)) e->refresh_items(); }
void el_list_select(std::uint64_t h, std::uint32_t index, std::int32_t notify) {
    ui::Element* e = live_element("ui_element_list_select", h);
    if (e == nullptr || e->type() != "ListView" || index >= (e->virtual_list() ? e->item_count() : e->child_count())) return;
    const bool changed = e->selected_index() != index;
    e->set_selected_index(index);
    if (e->virtual_list()) e->scroll_to_index(index);
    else for (std::size_t i = 0; i < e->child_count(); ++i) e->child(i)->set_pseudo(ui::Pseudo::Selected, i == index);
    if (changed && notify != 0) {
        if (Doc* d = doc_of(e)) d->doc->push_bindings();
        if (e->on_change) e->on_change(*e);
    }
}
void el_list_scroll(std::uint64_t h, std::uint32_t index) { if (ui::Element* e = live_element("ui_element_list_scroll", h)) e->scroll_to_index(index); }
std::uint64_t el_list_row(std::uint64_t h, std::uint32_t index) {
    ui::Element* e = live_element("ui_element_list_row", h);
    if (e != nullptr) for (const ui::ElementPtr& row : e->children()) if (row->row_index() == index) return handle_of(row.get());
    return 0;
}
std::int32_t doc_modal(std::uint64_t id, std::int32_t modal, std::int32_t write) {
    Doc* d = doc(id);
    if (d == nullptr) return 0;
    if (write != 0) d->doc->set_modal(modal != 0);
    return d->doc->modal() ? 1 : 0;
}
std::int32_t doc_order(std::uint64_t id, std::int32_t order, std::int32_t write) {
    Doc* d = doc(id);
    if (d == nullptr) return 0;
    if (write != 0 && order != d->doc->sorting_order()) {
        d->doc->set_sorting_order(order);
        d->changed = true;
        sort_documents();
    }
    return d->doc->sorting_order();
}
std::uint32_t el_caret(std::uint64_t h, std::uint32_t index, std::int32_t write) {
    ui::Element* e = live_element("ui_element_caret", h);
    if (e == nullptr || !e->text_field()) return 0;
    if (write != 0) {
        std::size_t count = 0;
        for (char c : e->text()) if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++count;
        const std::size_t c = std::min(count, static_cast<std::size_t>(index));
        e->set_caret(e->password() ? e->mask_run().snap(c) : c);  // a password field's caret stands between clusters
    }
    return static_cast<std::uint32_t>(e->caret());
}
std::uint32_t el_flex_direction(std::uint64_t h) {
    ui::Element* e = live_element("ui_element_flex_direction", h);
    if (e == nullptr) return 0;
    switch (e->style().flex_direction) {
        case ui::FlexDirection::Column: return 0;
        case ui::FlexDirection::ColumnReverse: return 1;
        case ui::FlexDirection::Row: return 2;
        case ui::FlexDirection::RowReverse: return 3;
    }
    return 0;
}
std::uint32_t el_selection(std::uint64_t h, std::uint32_t* caret, std::uint32_t* anchor, std::int32_t write) {
    ui::Element* e = live_element("ui_element_selection", h);
    if (e == nullptr || !e->text_field()) return 0;
    if (write != 0) {
        std::size_t count = 0;
        for (char c : e->text()) if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++count;
        const std::size_t c = caret != nullptr ? std::min(count, static_cast<std::size_t>(*caret)) : e->caret();
        const std::size_t a = anchor != nullptr ? std::min(count, static_cast<std::size_t>(*anchor)) : c;
        if (e->password()) e->set_selection(e->mask_run().snap(c), e->mask_run().snap(a)); else e->set_selection(c, a);
    }
    if (caret != nullptr) *caret = static_cast<std::uint32_t>(e->caret());
    if (anchor != nullptr) *anchor = static_cast<std::uint32_t>(e->selection_anchor());
    return 1;
}
void paint_text(void* list, std::uint64_t h, const char* text, std::uint32_t length, float x, float y, float max_width, const JageRgba* color) {
    ui::Element* e = element(h);
    Doc* d = doc_of(e);
    if (d == nullptr || list == nullptr || color == nullptr) return;
    ensure_measure(*d);
    ui::TextStyle& style = state().text_style;
    d->painter->text_style_of(*e, max_width, style);
    const ui::PaintScope painting;  // a miss first seen here is drawn by this paint on a fixed clock
    ui::TextBlock& block = state().paint_block;
    ui::layout_text(view(text, length), style, d->painter->fonts(), state().text_scratch, block);
    const ui::ComputedStyle& computed = e->style();
    if (d->painter->fonts().clock() == ui::GlyphClock::Fixed && block.pending_glyphs != 0)
        core::emit(core::Severity::Error, "script-ui", "the painted text of " + std::string(e->type()) + (e->name().empty() ? std::string() : " '" + e->name() + "'") + " was painted on a fixed clock with " +
                   std::to_string(block.pending_glyphs) + " glyph(s) asked for before the paint: the run does not replay the same");
    // drawn whole or not at all: a text whose glyphs are on their way is drawn once they are all there
    if (!block.complete(d->painter->fonts()) || !ui::pixel_glyphs_ready(block, d->painter->fonts(), style.font_size, computed.text_outline, d->doc->pixel_grid())) {
        static_cast<ui::DrawList*>(list)->wait_for_text();
        return;
    }
    const ui::Rect& r = e->box().world;
    static_cast<ui::DrawList*>(list)->text(block, d->painter->fonts(), r.x + x, r.y + y, ui::Color::rgba(color->r, color->g, color->b, color->a), style.font_size,
        computed.text_outline, computed.text_outline_color, computed.text_shadow, computed.text_shadow_color, computed.text_shadow_offset[0], computed.text_shadow_offset[1], d->doc->pixel_grid());
}
static_assert(JAGE_GLYPH_NONE == static_cast<std::uint32_t>(ui::GlyphId::None));
static_assert(JAGE_GLYPH_KEY_FIRST == static_cast<std::uint32_t>(ui::GlyphId::KeyFirst));
static_assert(JAGE_GLYPH_MOUSE_LEFT == static_cast<std::uint32_t>(ui::GlyphId::MouseLeft));
static_assert(JAGE_GLYPH_MOUSE_WHEEL_X == static_cast<std::uint32_t>(ui::GlyphId::MouseWheelX));
static_assert(JAGE_GLYPH_PAD_SOUTH == static_cast<std::uint32_t>(ui::GlyphId::PadSouth));
static_assert(JAGE_GLYPH_PAD_RIGHT_STICK_RIGHT == static_cast<std::uint32_t>(ui::GlyphId::PadRightStickRight));
static_assert(JAGE_GLYPH_TOUCH_TAP == static_cast<std::uint32_t>(ui::GlyphId::TouchTap));
static_assert(JAGE_GLYPH_TOUCH_DRAG == static_cast<std::uint32_t>(ui::GlyphId::TouchDrag));
static_assert(JAGE_GLYPH_NATIVE_KEY_FIRST == static_cast<std::uint32_t>(ui::GlyphId::NativeKeyFirst));
static_assert(JAGE_GLYPH_COUNT == static_cast<std::uint32_t>(ui::GlyphId::Count));

std::uint32_t glyph_text(std::uint32_t device_class, std::uint32_t glyph, char* out, std::uint32_t capacity) {
    if (glyph >= JAGE_GLYPH_COUNT) return 0;
    const auto cls = device_class < static_cast<std::uint32_t>(platform::DeviceClass::Count)
        ? static_cast<platform::DeviceClass>(device_class)
        : platform::DeviceClass::None;
    const std::string_view text = ui::glyph_set(cls).text(static_cast<ui::GlyphId>(glyph));
    if (out != nullptr && capacity > 0) {
        const std::size_t n = std::min(text.size(), static_cast<std::size_t>(capacity));
        if (n > 0) std::memcpy(out, text.data(), n);
    }
    return static_cast<std::uint32_t>(text.size());
}

std::uint32_t glyph_native_key(std::uint32_t code) {
    return static_cast<std::uint32_t>(ui::native_key_glyph(code));
}

std::uint64_t glyph_set_builtin(const char* name, std::uint32_t length) {
    const std::string_view sv = view(name, length);
    if (sv == "keyboard-mouse") return 1;
    if (sv == "letters") return 2;
    return 0;
}

void glyph_set_use(std::uint32_t device_class, std::uint32_t variant, std::uint64_t set_handle) {
    if (device_class >= static_cast<std::uint32_t>(platform::DeviceClass::Count) || variant > 255) return;
    const auto cls = static_cast<platform::DeviceClass>(device_class);
    const auto var = static_cast<std::uint8_t>(variant);
    if (set_handle == 0) {
        ui::use_glyph_set(cls, var, nullptr);
        return;
    }
    const ui::GlyphSet* raw = nullptr;
    if (set_handle == 1) raw = &ui::builtin_glyph_set("keyboard-mouse");
    else if (set_handle == 2) raw = &ui::builtin_glyph_set("letters");
    else if (set_handle == 3) raw = &ui::builtin_glyph_set("");
    if (raw != nullptr) ui::use_glyph_set(cls, var, std::shared_ptr<const ui::GlyphSet>(std::shared_ptr<const void>{}, raw));
}

void paint_glyph(void* list, std::uint64_t h, std::uint32_t device_class, std::uint32_t glyph, float x, float y, float height, const JageRgba* ink) {
    ui::Element* e = element(h);
    Doc* d = doc_of(e);
    if (d == nullptr || list == nullptr || ink == nullptr || glyph >= JAGE_GLYPH_COUNT || !(height > 0.0f)) return;
    ensure_measure(*d);
    const auto cls = device_class == JAGE_DEVICE_CLASS_NONE
        ? platform::active_device_class()
        : (device_class < static_cast<std::uint32_t>(platform::DeviceClass::Count)
            ? static_cast<platform::DeviceClass>(device_class)
            : platform::DeviceClass::None);
    const ui::GlyphSet& set = ui::glyph_set(cls);
    const auto gid = static_cast<ui::GlyphId>(glyph);
    const float w = ui::glyph_width(d->painter->fonts(), set, gid, height);
    const ui::Rect& r = e->box().world;
    const ui::GlyphStyle style{ui::Color::rgba(ink->r, ink->g, ink->b, ink->a), ui::Color{0, 0, 0, 0}, 0.0f};
    const ui::PaintScope painting;
    ui::draw_glyph(*static_cast<ui::DrawList*>(list), &d->painter->fonts(), set, gid, ui::Rect{r.x + x, r.y + y, w, height}, style, nullptr, {}, e->style().font_family);
}
void el_repaint(std::uint64_t h) { if (ui::Element* e = live_element("ui_element_repaint", h)) e->mark_layout_dirty(); }
void el_bring_to_front(std::uint64_t h) {
    ui::Element* e = live_element("ui_element_bring_to_front", h);
    if (e == nullptr || e->parent() == nullptr || e->index_in_parent() + 1 == e->parent()->child_count()) return;
    (void)e->parent()->move(e->parent()->child_count(), *e);  // keeps the focus, a held press and the capture
}
void el_send(std::uint64_t h, std::uint32_t kind) {
    ui::Element* e = live_element("ui_element_send", h);
    if (e == nullptr || !e->enabled()) return;
    if (kind != JAGE_UI_CLICK && kind != JAGE_UI_SUBMIT) return;
    // a submit in a document runs as Enter does: trickle-down, bubble, then the click unless prevented
    if (kind == JAGE_UI_SUBMIT) if (Doc* d = doc_of(e)) { (void)d->doc->submit(*e); return; }
    if (e->type() == "Toggle") {
        e->set_checked(!e->checked());
        if (e->on_change) e->on_change(*e);
    }
    if (e->on_click) e->on_click(*e);
}
void el_navigate(std::uint64_t h, std::uint32_t direction) {
    ui::Element* e = live_element("ui_element_navigate", h);
    if (e == nullptr || !e->enabled() || direction > JAGE_NAV_DOWN) return;
    if (Doc* d = doc_of(e)) (void)d->doc->navigate(*e, static_cast<ui::NavigationDirection>(direction));
}
void doc_set_safe_insets(std::uint64_t id, const float* insets) {
    Doc* d = doc(id);
    if (d == nullptr) return;
    d->custom_insets = insets != nullptr;
    if (insets != nullptr) d->doc->set_safe_insets({insets[0], insets[1], insets[2], insets[3]});
    else refresh_insets(*d);
}
void doc_safe_area(std::uint64_t id, float* insets, float* rect) {
    const Doc* d = doc(id);
    const ui::Insets in = d != nullptr ? d->doc->safe_insets() : ui::Insets{};
    const ui::Rect r = d != nullptr ? d->doc->safe_rect() : ui::Rect{};
    if (insets != nullptr) { insets[0] = in.top; insets[1] = in.right; insets[2] = in.bottom; insets[3] = in.left; }
    if (rect != nullptr) { rect[0] = r.x; rect[1] = r.y; rect[2] = r.width; rect[3] = r.height; }
}
std::int32_t el_cancel(std::uint64_t h) {
    ui::Element* e = live_element("ui_element_cancel", h);
    if (e == nullptr) return 0;
    Doc* d = doc_of(e);
    return d != nullptr && d->doc->cancel(*e) ? 1 : 0;
}
void el_set_image(std::uint64_t h, std::uint64_t texture) {
    ui::Element* e = live_element("ui_element_set_image", h);
    if (e == nullptr) return;
    const TextureSource source(texture);
    const auto value = texture ? source.view() : std::string_view{};
    if (e->attribute_view("src") == value) return;
    e->set_attribute("src", value);
    e->mark_layout_dirty();
}
void paint_path(void* list, const float* points, std::uint32_t count, float width, const JageRgba* color, std::uint32_t flags) {
    if (list == nullptr || points == nullptr || count < 2 || color == nullptr) return;
    auto& dl = *static_cast<ui::DrawList*>(list);
    const ui::Color c = ui::Color::rgba(color->r, color->g, color->b, color->a);
    const std::span<const float> pts(points, static_cast<std::size_t>(count) * 2);
    if ((flags & JAGE_PAINT_FILL) != 0) { if (count >= 3) dl.polygon(pts, c); }
    else dl.polyline(pts, width, c, (flags & JAGE_PAINT_CLOSED) != 0);
}
std::uint32_t refuse_vector(const char* why) {
    State& s = state();
    if (!s.vector_refused) { s.vector_refused = true; core::emit(core::Severity::Warning, "script-ui", std::string("a painted path was refused and drew nothing: ") + why + " (reported once)"); }
    return 0;
}
std::uint32_t paint_vector(void* list, const float* commands, std::uint32_t count, std::uint32_t flags, const JageRgba* color, float width, std::uint32_t join, std::uint32_t cap, float miter_limit) {
    State& s = state();
    if (list == nullptr || color == nullptr || !s.painting || (commands == nullptr && count != 0)) return 0;
    auto& dl = *static_cast<ui::DrawList*>(list);
    const ui::Rect box = s.paint_box;
    assets::VecPathBuilder& b = s.path;
    b.clear();
    b.set_offset(box.x, box.y);
    b.set_tolerance(dl.vector_tolerance());
    for (std::uint32_t i = 0; i < count;) {
        const float op = commands[i];
        std::uint32_t n = 0;
        if (op == static_cast<float>(JAGE_VECTOR_OP_MOVE) || op == static_cast<float>(JAGE_VECTOR_OP_LINE)) n = 2;
        else if (op == static_cast<float>(JAGE_VECTOR_OP_QUAD)) n = 4;
        else if (op == static_cast<float>(JAGE_VECTOR_OP_CUBIC) || op == static_cast<float>(JAGE_VECTOR_OP_ARC)) n = 6;
        else if (op == static_cast<float>(JAGE_VECTOR_OP_ARC_TO)) n = 5;
        else if (op == static_cast<float>(JAGE_VECTOR_OP_CLOSE)) n = 0;
        else return refuse_vector("an unknown command");
        if (count - i - 1 < n) return refuse_vector("a command cut short");
        const float* a = commands + i + 1;
        for (std::uint32_t k = 0; k < n; ++k) if (!std::isfinite(a[k])) return refuse_vector("an operand that is not finite");
        switch (static_cast<std::uint32_t>(op)) {
            case JAGE_VECTOR_OP_MOVE: b.move_to(a[0], a[1]); break;
            case JAGE_VECTOR_OP_LINE: b.line_to(a[0], a[1]); break;
            case JAGE_VECTOR_OP_QUAD: b.quad_to(a[0], a[1], a[2], a[3]); break;
            case JAGE_VECTOR_OP_CUBIC: b.cubic_to(a[0], a[1], a[2], a[3], a[4], a[5]); break;
            case JAGE_VECTOR_OP_ARC:
                if (a[2] < 0) return refuse_vector("a negative radius");
                b.arc(a[0], a[1], a[2], a[3], a[4], a[5] != 0);
                break;
            case JAGE_VECTOR_OP_ARC_TO:
                if (a[4] < 0) return refuse_vector("a negative radius");
                b.arc_to(a[0], a[1], a[2], a[3], a[4]);
                break;
            default: b.close(); break;
        }
        i += 1 + n;
    }
    const ui::Color c = ui::Color::rgba(color->r, color->g, color->b, color->a);
    bool ok = true;
    if ((flags & JAGE_VECTOR_FILL) != 0) ok = dl.fill_path(b.contours(), (flags & JAGE_VECTOR_EVEN_ODD) != 0 ? assets::VecFillRule::EvenOdd : assets::VecFillRule::NonZero, c, &box);
    if ((flags & JAGE_VECTOR_STROKE) != 0) {
        assets::VecStrokeStyle st;
        st.width = std::isfinite(width) ? width : 0;
        st.join = join == JAGE_VECTOR_JOIN_ROUND ? assets::VecJoin::Round : join == JAGE_VECTOR_JOIN_BEVEL ? assets::VecJoin::Bevel : assets::VecJoin::Miter;
        st.cap = cap == JAGE_VECTOR_CAP_ROUND ? assets::VecCap::Round : cap == JAGE_VECTOR_CAP_SQUARE ? assets::VecCap::Square : assets::VecCap::Butt;
        st.miter_limit = std::isfinite(miter_limit) && miter_limit >= 1 ? miter_limit : 1;
        ok = dl.stroke_path(b.contours(), st, c, &box) && ok;
    }
    if (!ok) return refuse_vector("a path past the tessellator's limits (vertices, bands, spans, sweep work) or with coordinates out of range");
    return 1;
}
void paint_mesh(void* list, const float* vertices, std::uint32_t count, const std::uint32_t* indices, std::uint32_t index_count, std::uint64_t texture) {
    if (list == nullptr || vertices == nullptr || indices == nullptr || count == 0 || index_count < 3) return;
    State& s = state();
    std::uint64_t key = 0;
    if (texture != 0) {
        // the texture by the source an Image would name: uploaded with the document's images after the paint
        ui::TextureRef ref;
        if (!s.images->resolve(TextureSource(texture).view(), ref, nullptr)) return;
        key = ref.key;
        if (std::find(s.painted.begin(), s.painted.end(), texture) == s.painted.end()) s.painted.push_back(texture);
    }
    std::vector<ui::MeshVertex>& mesh = s.mesh_vertices;
    mesh.resize(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        const float* f = vertices + static_cast<std::size_t>(i) * 8;
        mesh[i] = ui::MeshVertex{f[0], f[1], f[2], f[3], ui::Color::rgba(f[4], f[5], f[6], f[7])};
    }
    static_cast<ui::DrawList*>(list)->mesh(mesh, std::span<const std::uint32_t>(indices, index_count), key);
}

void ui_attach(JageUiEventFn fn) { state().dispatch = fn; }

std::uint32_t ui_element_query_snapshot(std::uint64_t h, const char* selector, std::uint32_t length, void** data) {
    std::vector<std::uint64_t> ids;
    if (ui::Element* e = live_element("ui_element_query_snapshot", h)) {
        std::vector<ui::Element*> found;
        e->query(view(selector, length), found);
        for (ui::Element* match : found) ids.push_back(handle_of(match));
    }
    return static_cast<std::uint32_t>(owned_array<std::uint64_t>(ids, data));
}

}  // namespace

void draw_targets(const renderer::RenderSettings* scene = nullptr, std::uint64_t preview_world = 0);
void sweep_images();
void settle_fonts();
void forget_settled_images();

// An image laid out at its placeholder size measures again once its decode arrived: its Image elements' layouts are marked.
void relayout_arrived_images() {
    State& s = state();
    std::vector<std::uint64_t> arrived;
    s.images->take_arrived_unsized(arrived);
    if (arrived.empty()) return;
    std::set<std::string, std::less<>> sources;
    for (const std::uint64_t key : arrived)
        if (const auto it = s.shown_images.find(key); it != s.shown_images.end()) for (const auto& [src, named_at] : it->second.sources) sources.insert(src);
    if (sources.empty()) return;
    for (auto& [id, d] : s.docs)
        d->doc->root().visit([&](ui::Element& e) {
            if (e.type() != "Image" || !sources.contains(ui::image_source(e))) return;
            e.mark_layout_dirty();
            ++s.arrival_relayouts;
        });
}

// A project font whose file was imported again is read on a job, its glyph pages with it, and replaces its face at the start of a frame;
// until then, and when the file is no font, the texts keep the earlier one.
void refresh_project_faces(State& s) {
    if (const AssetStamp now = asset_stamp(); now != s.font_stamp) {
        s.font_stamp = now;
        for (const auto& [path, known] : s.project_fonts) {
            if (now.db == nullptr) break;
            const auto record = now.db->find_path(known.relative);
            const ui::FontFace& face = s.fonts->face(known.face);
            core::Sha256 held;
            if (known.relative.empty() || record == nullptr || record->content_hash == core::Sha256{} || !face.font_hash(held)) continue;
            const auto running = std::ranges::find(s.font_reads, known.face, [](const auto& r) { return r->face; });
            if (running != s.font_reads.end()) {
                if ((*running)->hash == record->content_hash) continue;
                s.font_reads.erase(running);
            }
            if (record->content_hash == held) continue;
            auto read = std::make_shared<ProjectFaceRead>();
            read->face = known.face;
            read->hash = record->content_hash;
            s.font_reads.push_back(read);
            auto work = [read, path, sets = s.glyph_sets, params = assets::GlyphPageParams{face.atlas.pixel_size, face.atlas.radius, face.color_pixel_size, assets::kGlyphPageSize, {}}] {
                std::vector<std::uint8_t> bytes;
                auto font = std::make_shared<assets::Font>();
                if (!platform::read_file(path, bytes)) read->error = "cannot read " + path;
                else if (core::sha256(bytes) != read->hash) read->error = path + " changed again while it was read";
                else if (font->load(bytes, read->error)) {
                    read->paged = sets && sets->set_for(path, *font, read->hash, read->pages, params);
                    read->font = std::move(font);
                }
                read->done.store(true, std::memory_order_release);
            };
            if (jobs::started()) {
                jobs::JobDesc jd;
                jd.name = "ui-project-font";
                jd.subsystem = "script-ui";
                jd.background = true;
                jd.fn = std::move(work);
                jobs::run(std::move(jd));
            } else {
                work();
            }
        }
    }
    std::erase_if(s.font_reads, [&s](const std::shared_ptr<ProjectFaceRead>& read) {
        if (read->told || !read->done.load(std::memory_order_acquire)) return false;
        if (read->font == nullptr) {  // kept: the same content is not read again
            read->told = true;
            core::emit(core::Severity::Warning, "script-ui", "font " + read->error + "; its text keeps the earlier font");
            return false;
        }
        std::string error;
        if (s.fonts->replace_font(read->face, read->font, read->hash) && read->paged && !s.fonts->face(read->face).adopt_pages(read->pages, error) && !error.empty())
            core::emit(core::Severity::Warning, "script-ui", "the glyph pages of " + s.fonts->face(read->face).source_path() + " are not taken: " + error);
        return true;
    });
}

namespace {
std::mutex panel_mutex;
std::map<renderer::Renderer*, std::unique_ptr<ui::PanelRenderer>> panel_sources;

ui::PanelRenderer* panel_source(renderer::Renderer* renderer) {
    std::lock_guard lock(panel_mutex);
    const auto it = panel_sources.find(renderer);
    return it != panel_sources.end() ? it->second.get() : nullptr;
}

PanelHost& panel_host(ecs::World& world, bool preview = false) {
    auto& h = (preview ? state().previews : state().surfaces)[world.id()];
    if (!h.view) {
        keep_world(world);
        h.view = std::make_unique<ui::PanelView>(world);
        h.cameras = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<renderer::Camera>()}, {}, {}, {}, false});
    }
    return h;
}

void cancel_panel(Doc& d) {
    auto& s = state();
    for (auto& owner : s.owners) if (owner.doc == d.id) owner.cancelled = true;
    for (auto& held : s.hand) if (held == d.id) held = 0;
    if (s.panel_focus == d.id) s.panel_focus = 0;
    d.panel_input = false;
    d.last_x = d.last_y = kNoPointer;
    d.mouse_buttons = 0;
    d.doc->pointer_cancel();
    if (!d.closed) d.doc->focus(nullptr);
}

void size_panel(Doc& d, const ui::PanelSurface& surface, float scale, std::uint64_t image) {
    const auto& c = surface.panel.clear;
    JageUiPanel panel{};
    panel.clear = 1;
    panel.clear_r = c.r; panel.clear_g = c.g; panel.clear_b = c.b; panel.clear_a = c.a;
    panel.scale = scale;
    panel.target_texture = image;
    d.width = static_cast<float>(surface.width);
    d.height = static_cast<float>(surface.height);
    if (d.doc->pixel_grid() != scale) {
        d.doc->set_pixel_grid(scale);
        if (d.painter) d.painter->set_pixel_grid(scale);
        d.changed = true;
    }
    doc_set_panel(d.id, &panel);
    ensure_measure(d);
}

bool prepare_panels(ecs::World& world, const renderer::RenderSettings& settings, bool scene) {
    auto& s = state();
    auto& h = panel_host(world, scene);
    auto* source = panel_source(host().renderer);
    if (!h.view->any() && !h.active && (scene || !s.panel_world)) {
        if (source && !source->empty()) { gate(); source->start(0); }
        return false;
    }
    JAGE_PROFILE_ZONE("ui.world.panels", "ui");
    h.camera = renderer::Renderer::upcoming_camera(world, settings, *h.cameras);
    h.view->gather_panels(h.camera);
    h.width = scene || !host().width ? settings.width : host().width;
    h.height = scene || !host().height ? settings.height : host().height;
    if (!scene) s.panel_world = world.id();
    if (source) {
        gate();
        source->start(world.id());
    }
    h.active = h.view->any();
    s.frame_order.assign(s.order.begin(), s.order.end());
    for (const auto id : s.frame_order) {
        auto* d = doc(id);
        if (!d || !d->surface || (scene && d->surface != world.id())) continue;
        d->panel_visible = false;
        if (d->surface != world.id() || !h.view->find(d->panel_entity)) {
            if (!scene && d->panel_input) cancel_panel(*d);
        }
    }
    const auto prepare = [&](const ui::PanelSurface& surface, bool primary) {
        const auto id = ui_document_of_entity(world, surface.entity);
        auto* d = doc(id);
        if (!d || d->panel_visible) return;
        const float scale = settings.world_panel_scale;
        const auto image = source ? source->target(surface, scale) : 0;
        size_panel(*d, surface, scale, image);
        d->panel_visible = !source || image;
        const bool active = primary && surface.panel.interactive && d->panel_visible;
        if (!scene) {
            if (!active && d->panel_input) {
                cancel_panel(*d);
                if (!doc(id)) return;
            }
            d->panel_input = active;
        }
        if (scene || !d->laid_out) {
            (void)d->update(0);
            d->laid_out = true;
        }
    };
    for (const auto& surface : h.view->surfaces()) prepare(surface, true);
    if (h.active && !scene) {
        for (auto& chunk : h.cameras->chunks()) {
            const auto cameras = chunk.get_read<renderer::Camera>();
            for (std::uint32_t i = 0; i < chunk.count; ++i) {
                if (!chunk.enabled(i) || chunk.entities()[i].id() == h.camera.entity) continue;
                renderer::ExtractedCamera camera;
                camera.camera = cameras[i];
                camera.valid = true;
                camera.world = scene::world_matrix(world, chunk.entities()[i]);
                if (!h.secondary) h.secondary = std::make_unique<ui::PanelView>(world);
                h.secondary->gather_panels(camera);
                for (const auto& surface : h.secondary->surfaces()) prepare(surface, false);
            }
        }
    }
    if (source) source->finish();
    if (!scene && !h.active) s.panel_world = 0;
    return h.active;
}

renderer::Ray panel_ray(const float* ray) {
    return {{ray[0], ray[1], ray[2]}, {ray[3], ray[4], ray[5]}};
}

PanelHost& ray_view(ecs::World& world) {
    auto& h = panel_host(world);
    if (state().panel_world != world.id()) {
        h.camera = renderer::Renderer::upcoming_camera(world, render_settings_bound(), *h.cameras);
        if (h.camera.valid && h.camera.entity && !render_settings_bound().view)
            h.camera.world = scene::world_matrix(world, ecs::Entity::from_id(h.camera.entity));
        h.view->gather_panels(h.camera, true);
    }
    return h;
}

std::uint64_t panel_raycast(JageWorld* w, const float* ray, float reach, float* values) {
    if (!w || !ray || !values) return 0;
    auto& world = world_of(w);
    auto& h = ray_view(world);
    ui::WorldPanelHit hit;
    if (!ui::pick_world_panel(world, h.view->surfaces(), panel_ray(ray), reach, hit) && !hit.blocked) return 0;
    values[0] = hit.distance; values[1] = hit.x; values[2] = hit.y;
    values[3] = hit.point.x; values[4] = hit.point.y; values[5] = hit.point.z;
    values[6] = hit.blocked ? 1.0f : 0.0f;
    return hit.entity.id();
}

void panel_focus(JageWorld* w, std::uint64_t entity) {
    if (!w) return;
    auto& world = world_of(w);
    auto& h = ray_view(world);
    const auto* surface = h.view->find(ecs::Entity::from_id(entity));
    if (!surface || !surface->panel.interactive) return;
    const auto id = ui_document_of_entity(world, surface->entity);
    blur_other_screen_documents(id);
    if (auto* d = doc(id)) {
        state().panel_focus = id;
        if (!d->doc->focused()) d->doc->focus_next();
    }
}

std::int32_t panel_pointer(JageWorld* w, const float* ray, std::uint32_t kind, std::uint32_t pointer, float wheel) {
    if (!w || !ray || pointer < 16 || pointer >= 32 || !kind || kind > 5) return 0;
    auto& world = world_of(w);
    auto& h = ray_view(world);
    auto& held = state().hand[pointer - 16];
    const auto r = panel_ray(ray);
    ui::WorldPanelHit hit;
    Doc* d = doc(held);
    if (kind == 5 || kind == 1 || (d && (d->surface != world.id() || !h.view->find(d->panel_entity)))) {
        held = 0;
        if (d) d->doc->pointer_cancel(pointer);
        if (kind != 1) return d != nullptr;
        d = nullptr;
    }
    if (d) {
        if (!ui::project_on_world_panel(*h.view->find(d->panel_entity), r, hit)) {
            held = 0;
            d->doc->pointer_cancel(pointer);
            return 1;
        }
    } else {
        if (kind == 2 || !ui::pick_world_panel(world, h.view->surfaces(), r, 0, hit)) return 0;
        d = doc(ui_document_of_entity(world, hit.entity));
        if (!d) return 0;
        if (!d->laid_out) {
            size_panel(*d, *h.view->find(hit.entity), 1, 0);
            (void)d->update(0);
            d->laid_out = true;
        }
    }
    ui::PointerEvent event;
    event.pointer_id = pointer;
    event.x = hit.x; event.y = hit.y;
    event.button = ui::PointerButton::Left;
    event.touch = true;
    event.pointer_type = ui::PointerType::Touch;
    event.pressure = kind == 1 || (kind == 3 && held) ? 1.0f : 0.0f;
    switch (kind) {
        case 1:
            state().panel_focus = held = d->id;
            blur_other_screen_documents(held);
            if (auto* target = doc(held)) target->doc->pointer_down(event);
            break;
        case 2: held = 0; d->doc->pointer_up(event); break;
        case 3: d->doc->pointer_move(event); break;
        case 4: event.wheel_y = wheel * ui::kWheelUnitsPerNotch; d->doc->pointer_wheel(event); break;
        default: return 0;
    }
    return 1;
}

LabelHost& labels(ecs::World& world) {
    auto& h = state().labels[world.id()];
    if (!h.query) {
        keep_world(world);
        h.query = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<ui::WorldLabel>()}, {}, {}, {}, false});
        h.camera = std::make_unique<ecs::Query>(world, ecs::QueryDesc{{ecs::type_id<renderer::Camera>()}, {}, {}, {}, false});
    }
    return h;
}

LabelHost& ensure_labels(ecs::World& world) {
    auto& h = labels(world);
    if (!h.layer || !doc(h.id)) {
        h.id = doc_create(0, 0);
        auto& d = *doc(h.id);
        const auto& options = state().label_options;
        d.panel.scale_with_screen = JAGE_UI_SCALE_CONSTANT_PHYSICAL_SIZE;
        d.panel.scale = 1;
        layout_size(d);
        ensure_measure(d);
        (void)doc_order(h.id, options.sorting_order, 1);
        auto* root = &d.doc->root();
        h.layer = std::make_unique<ui::LabelLayer>(world, *d.doc, options);
        if (root != &d.doc->root()) {
            state().roots.erase(root);
            adopt_root(d);
        }
        if (state().label_world != world.id()) d.doc->root().set_inline_property("display", "none");
    }
    return h;
}

void update_labels(float dt) {
    auto* shown = ui_presented();
    auto& s = state();
    const auto id = shown ? shown->id() : 0;
    if (s.label_world != id) {
        for (auto& [key, h] : s.labels) if (auto* d = doc(h.id)) {
            d->doc->root().set_inline_property("display", key == id ? "flex" : "none");
            h.layer->settle();
        }
        s.label_world = id;
    }
    if (!shown) return;
    auto& h = labels(*shown);
    if (!h.layer && !h.query->any()) return;
    ensure_labels(*shown);
    auto& d = *doc(h.id);
    layout_size(d);
    const auto& settings = render_settings_bound();
    const auto camera = host().renderer ? renderer::Renderer::upcoming_camera(*shown, settings, *h.camera) : renderer::ExtractedCamera{};
    h.layer->update_labels(camera, settings, dt);
}

ui::LabelLayer* existing(JageWorld* w) {
    if (!w) return nullptr;
    auto& all = state().labels;
    auto it = all.find(world_of(w).id());
    return it != all.end() && doc(it->second.id) ? it->second.layer.get() : nullptr;
}
std::uint64_t label_document(JageWorld* w) { return w ? ensure_labels(world_of(w)).id : 0; }
std::uint64_t label_element(JageWorld* w, std::uint64_t entity) {
    auto* l = existing(w);
    return l ? handle_of(l->element(ecs::Entity::from_id(entity))) : 0;
}
void label_text(JageWorld* w, std::uint64_t entity, const char* text, std::uint32_t length) {
    if (w) ensure_labels(world_of(w)).layer->set_text(ecs::Entity::from_id(entity), view(text, length));
}
ui::LabelHandle unpack_label(std::uint64_t id) { return {static_cast<std::uint32_t>(id), static_cast<std::uint32_t>(id >> 32)}; }
std::uint64_t label_attach(JageWorld* w, std::uint64_t el, std::uint64_t entity, const double* position, const void* value, std::uint32_t size) {
    auto* e = element(el);
    auto* l = existing(w);
    if (!l || !e || !value || size != sizeof(ui::WorldLabel)) return 0;
    ui::WorldLabel desc;
    std::memcpy(&desc, value, sizeof desc);
    const auto h = position ? l->attach(*e, position, desc) : l->attach(*e, ecs::Entity::from_id(entity), desc);
    return (static_cast<std::uint64_t>(h.generation) << 32) | h.index;
}
void label_move(JageWorld* w, std::uint64_t handle, const double* position) {
    if (auto* l = existing(w)) l->move(unpack_label(handle), position);
}
void label_detach(JageWorld* w, std::uint64_t handle) {
    if (auto* l = existing(w)) l->detach(unpack_label(handle));
}
std::int32_t label_state(JageWorld* w, std::uint64_t entity, std::uint64_t handle, float* values, std::uint32_t* flags) {
    auto* l = existing(w);
    ui::WorldLabelState s;
    if (!l || !values || !flags || !(handle ? l->state(unpack_label(handle), s) : l->state(ecs::Entity::from_id(entity), s))) return 0;
    values[0] = s.x;
    values[1] = s.y;
    values[2] = s.opacity;
    values[3] = s.distance;
    values[4] = s.edge_angle;
    *flags = s.slot | (s.shown ? 256u : 0u) | (s.clamped ? 512u : 0u) | (s.occluded ? 1024u : 0u) | (s.blocked ? 2048u : 0u);
    return 1;
}
std::uint32_t label_keep(JageWorld* w, std::uint64_t el) {
    auto* e = element(el);
    return w && e ? ensure_labels(world_of(w)).layer->keep_out(*e) : 0;
}
void label_release(JageWorld* w, std::uint32_t id) { if (auto* l = existing(w)) l->remove_keep_out(id); }
void label_settle(JageWorld* w) { if (auto* l = existing(w)) l->settle(); }
}  // namespace

void ui_mark_panel(std::uint64_t document, std::uint64_t world, ecs::Entity entity) {
    if (auto* d = doc(document)) {
        d->surface = world;
        d->panel_entity = entity;
    }
}

void ui_release_panels(ecs::World& world) {
    auto& s = state();
    s.previews.erase(world.id());
    s.surfaces.erase(world.id());
    if (world.id() == s.panel_world) {
        s.panel_world = s.panel_focus = 0;
        s.hand = {};
        if (auto* source = panel_source(host().renderer)) source->start(0);
    }
}

void ui_release_labels(ecs::World& world) {
    auto& all = state().labels;
    auto it = all.find(world.id());
    if (it == all.end()) return;
    const auto id = it->second.id;
    if (id) gate();
    auto layer = std::move(it->second.layer);
    all.erase(it);
    layer.reset();
    if (id) doc_destroy(id);
}

void ui_label_options(const core::json::Value* v, std::vector<std::string>& issues) {
    ui::read_label_options(state().label_options, v, issues);
}

void ui_frame(float dt) {
    (void)bindings_localized_asset_resolver()->poll_pending_loads();
    State& s = state();
    // glyphs and faces the jobs finished, placed in request order; a face read since lays the documents out again
    if (s.fonts) {
        if (s.picture_frame && !s.target_order.empty()) {
            const ui::PictureScope picture;
            s.fonts->settle();
        } else s.fonts->place_finished();
        refresh_project_faces(s);
        (void)s.fonts->drop_unheld();
        s.fonts->record_profiler_counters();
        if (s.fonts->face_revision() != s.face_revision) {
            s.face_revision = s.fonts->face_revision();
            // A fixed layout can read the face itself and draw it before the next frame sees the revision.
            for (auto& [id, d] : s.docs)
                if (screen(d.get()) || d->waiting || d->painted_faces != s.face_revision) d->doc->root().mark_layout_dirty();
        }
    }
    if (s.images->decodes_in_flight() != 0) {
        for (const Doc* d : s.target_order)
            for (const PanelImage& image : d->inputs)
                if (s.images->decoding(image.key)) (void)s.images->running(image.key);
    }
    sweep_images();
    relayout_arrived_images();
    forget_settled_images();
    update_labels(dt);
    if (auto* shown = ui_presented()) prepare_panels(*shown, render_settings_bound(), false);
    claim_frame();
    s.frame_order.assign(s.order.begin(), s.order.end());
    for (const std::uint64_t id : s.frame_order) {
        if (Doc* d = doc(id)) { ensure_measure(*d); layout_size(*d); }
    }
    route_input(dt);
    const Doc* typed_in = keyboard_taker();
    host().text_entry.store(typed_in != nullptr && typed_in->doc->captures_keyboard(), std::memory_order_relaxed);
    s.routed_frame = s.claimed_frame;
    for (const std::uint64_t id : s.frame_order) if (Doc* d = doc(id); d && (!d->surface || d->panel_visible)) { follow_project_localization(*d); (void)d->update(dt); }
    while (s.dispatching == 0 && !s.closed.empty()) {
        auto freed = std::move(s.closed);
        s.closed.clear();
        for (std::unique_ptr<Doc>& d : freed) {
            const ui::Document* panel = d->doc.get();
            d->doc.reset();
            s.panels.erase(panel);
        }
    }
    draw_targets();
}

void ui_layout_screen() {
    update_labels(0);
    // a geometry handler may make or destroy a document, which rebuilds the order
    const std::vector<std::uint64_t> ids = state().order;
    for (const std::uint64_t id : ids) {
        Doc* d = doc(id);
        if (!screen(d)) continue;
        ensure_measure(*d);
        layout_size(*d);
        (void)d->update(0.0f);
    }
}

bool ui_modal_visible() {
    return std::ranges::any_of(state().order, [](std::uint64_t id) { const Doc* d = doc(id); return visible_screen(d) && d->doc->modal(); });
}

bool ui_holds_contact(std::uint64_t contact) {
    claim_frame();
    State& s = state();
    if (contact != platform::kMousePointer && contact >= std::numeric_limits<std::uint32_t>::max()) return false;
    const std::uint32_t pointer = contact == platform::kMousePointer ? 0u : static_cast<std::uint32_t>(contact) + 1u;
    if (s.routed_frame != s.claimed_frame)
        for (auto it = s.claims.rbegin(); it != s.claims.rend(); ++it) if (it->pointer == pointer) return holds(it->doc);
    if (const Owner* o = owner(pointer, true); o != nullptr && holds(o->doc)) return true;
    for (const std::uint64_t id : s.order) if (const Doc* d = doc(id); screen(d) && d->doc->captured(pointer) != nullptr) return true;
    return false;
}

// Shared UI textures on the bound device; switching devices drops all canvases and forces re-upload.
bool ensure_device_textures() {
    State& s = state();
    if (host().device == nullptr) return false;
    gate();
    if (s.canvas_device != host().device) {
        s.canvas = nullptr;
        s.screen_canvases.clear();
        s.panel_graph.reset();
        s.canvas_hdr.reset();
        s.canvas_device = host().device;
        for (auto& [id, d] : s.docs) {
            d->uploaded.clear();
            if (d->target_revision != 0 && d->painter) d->painter->forget_drawn_text();
            d->changed = true;
            d->target_revision = 0;
        }
        s.copied.clear();
    }
    if (!s.textures || &s.textures->device() != host().device) {
        s.textures = pages_for(*host().device);
        s.textures->set_copy_limits(s.copy_limits);
    }
    return true;
}

// The canvas made beside the frames for this device in this format, else a new one.
std::unique_ptr<ui::CanvasRenderer> canvas_in(rhi::Format format) {
    if (UiCanvases* made = state().made_canvases.get(); made != nullptr && made->device == host().device) {
        if (made->hdr && format == rhi::Format::RGBA16Float) return std::move(made->hdr);
        if (made->canvas && format == made->screen) return std::move(made->canvas);
    }
    return std::make_unique<ui::CanvasRenderer>(*host().device, format);
}

// Render-texture UI canvas (linear RGBA16Float), created once per device independent of screen format.
bool ensure_hdr_canvas() {
    State& s = state();
    if (!ensure_device_textures()) return false;
    if (!s.canvas_hdr) {
        s.canvas_hdr = canvas_in(rhi::Format::RGBA16Float);
        s.canvas_hdr->share_textures(s.textures);
        if (!s.canvas_hdr->valid()) {
            core::emit(core::Severity::Error, "script-ui", "canvas renderer: " + s.canvas_hdr->error());
            return false;
        }
        if (s.fonts) s.canvas_hdr->register_fonts(*s.fonts);
    }
    return s.canvas_hdr->valid();
}

// Screen UI canvas, created in the target's actual format without recreating the HDR canvas.
bool ensure_screen_canvas(rhi::Format format) {
    State& s = state();
    if (!ensure_device_textures()) return false;
    auto& screen = s.screen_canvases[format];
    if (screen) {
        s.canvas = screen.get();
    } else {
        screen = canvas_in(format);
        s.canvas = screen.get();
        s.canvas->share_textures(s.textures);
        if (!s.canvas->valid()) {
            core::emit(core::Severity::Error, "script-ui", "canvas renderer: " + s.canvas->error());
            return false;
        }
        if (s.fonts) s.canvas->register_fonts(*s.fonts);
    }
    return s.canvas->valid();
}

// Once a frame: an image no element shows any more loses its decode and awaited upload; one whose element stays keeps its running
// decode and is withdrawn once finished and unpainted for over kUiImageUnpaintedFrames frames (manual 13, "Images").
void sweep_images() {
    State& s = state();
    ++s.sweeps;
    std::vector<std::uint64_t> keys;
    s.images->decoding_keys(keys);
    if (s.textures) s.textures->awaited_keys(keys);
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    if (keys.empty()) return;
    std::unordered_set<std::string> sources;
    bool walked = false;
    for (const std::uint64_t key : keys) {
        const auto it = s.shown_images.find(key);
        if (it != s.shown_images.end() && it->second.painted_at + 1 == s.sweeps) continue;
        bool shown = it != s.shown_images.end() && it->second.mesh;
        if (!shown && it != s.shown_images.end()) {
            if (!walked) {
                for (const auto& [id, d] : s.docs)
                    d->doc->root().visit([&](ui::Element& e) {
                        if (e.type() == "Image" && !e.attribute_view("src").empty()) sources.emplace(ui::image_source(e));
                        if (!e.style().background_image.empty()) sources.insert(e.style().background_image);
                    });
                walked = true;
            }
            for (const auto& [src, named_at] : it->second.sources) shown = shown || sources.contains(src);
        }
        const bool running = s.images->running(key);
        const bool stale = it != s.shown_images.end() && !running && s.sweeps - it->second.painted_at - 1 > kUiImageUnpaintedFrames;
        if (shown && !stale) continue;
        s.images->drop(key);
        if (s.textures) s.textures->withdraw(key);
    }
}

// The keys whose decode and upload are done leave shown_images once a frame went by without a paint of them, after the frame's arrivals
// found their sources there; one painted in the last frame stays, so a picture on screen costs no allocation a frame.
void forget_settled_images() {
    State& s = state();
    std::vector<std::uint64_t> pending;
    s.images->decoding_keys(pending);
    if (s.textures) s.textures->pending_keys(pending);
    std::erase_if(s.shown_images, [&](auto& entry) {
        // an animation's new sprite a step adds a source each: one no paint named for so long is forgotten
        std::erase_if(entry.second.sources, [&](const auto& source) { return s.sweeps - source.second - 1 > kUiImageUnpaintedFrames; });
        if (std::find(pending.begin(), pending.end(), entry.first) != pending.end()) return false;
        entry.second.mesh = false;  // the next paint says it again
        return entry.second.painted_at + 1 != s.sweeps;
    });
}

// A fixed clock settles the glyphs its layouts asked for before it paints (manual 13, "Glyph pages"): a run replays the same.
void settle_fonts() {
    State& s = state();
    look_for_due_fonts();
    if (s.fonts && s.fonts->clock() == ui::GlyphClock::Fixed) s.fonts->settle();
}

// A fixed clock, the fixed glyph path, a hidden, held or loading frame: every pending upload now (manual 13, "Images", "Glyph pages").
// On a fixed clock an image still pending at paint is an error: the run would not replay the same.
void settle_images() {
    State& s = state();
    if (!s.textures) { s.painted_images.clear(); return; }
    const bool fixed = jage::scripting::host_clock() >= 0;
    // text on the fixed path is drawn as soon as it is placed: its rectangles are recorded before the draw, never under the bound
    const bool fixed_glyphs = s.fonts && s.fonts->clock() == ui::GlyphClock::Fixed;
    if (fixed || fixed_glyphs || s.unbounded_uploads || s.picture_frame) s.textures->settle();
    if (fixed) {
        std::sort(s.painted_images.begin(), s.painted_images.end());
        for (const std::uint64_t key : s.painted_images)
            if ((s.images->decoding(key) || s.textures->pending(key)) && s.reported_pending.insert(key).second)
                core::emit(core::Severity::Error, "script-ui", "the image of " + s.image_names[key] + " was painted on a fixed clock before its pixels were uploaded: the run does not replay the same");
    }
    s.painted_images.clear();
}

// Paints a document and uploads the runtime textures its images show when they changed.
void paint(Doc& d, ui::CanvasRenderer& canvas, ui::DrawList& list) {
    State& s = state();
    s.images->set_inline(jage::scripting::host_clock() >= 0);  // a fixed clock decodes before it paints: a run replays the same
    ensure_measure(d);
    s.painted.clear();
    d.changed = false;
    d.painter->paint(*d.doc, list);
    d.extra_text_waiting = list.text_waiting();
    d.waiting = d.painter->texts_waiting() != 0 || d.extra_text_waiting;
    const bool target = !screen(&d);
    if (target) {
        d.inputs.clear();
        d.painted_faces = s.fonts->face_revision();
        d.assets = asset_stamp();
        d.resolve_again = false;
        if (d.waiting) {
            d.glyph_revision = s.fonts->revision();
            d.glyph_recorded = s.fonts->ready_seq();
        }
    }
    // what the painter drew is what is displayed: an image under display none, invisible, transparent or detached is in no batch
    std::vector<std::uint64_t>& drawn = s.drawn_keys;
    drawn.clear();
    for (const ui::DrawBatch& b : list.batches()) if (b.texture != 0) drawn.push_back(b.texture);
    std::sort(drawn.begin(), drawn.end());
    const auto displayed = [&](std::uint64_t key) { return std::binary_search(drawn.begin(), drawn.end(), key); };
    const auto note_shown = [&](std::uint64_t key, std::string_view src, const ui::Element* shown_by) {
        ShownImage& entry = s.shown_images[key];
        entry.painted_at = s.sweeps;
        if (shown_by == nullptr) entry.mesh = true;
        else if (const auto known = entry.sources.find(src); known != entry.sources.end()) known->second = s.sweeps;
        else entry.sources.emplace(src, s.sweeps);
        if (shown_by == nullptr) s.shown_by.assign("a mesh");
        else if (s.shown_by.assign(shown_by->type()); !shown_by->name().empty()) s.shown_by.append(" '").append(shown_by->name()).append("'");
        s.image_names[key].assign(s.shown_by);
    };
    auto image = [&](std::string_view src, const ui::Element* shown_by) {
        ui::TextureRef ref;
        std::uint64_t unbound = 0;
        if (target && src.starts_with(ui::kSpriteSource)) d.resolve_again = true;
        if (!s.images->resolve_image(src, ref, nullptr, target ? &unbound : nullptr)) {
            if (ref.key != 0) {
                note_shown(ref.key, src, shown_by);
                if (target) d.inputs.push_back({ref.key, s.images->version(ref.key)});
            } else if (target) d.resolve_again = true;
            return;
        }
        if (unbound != 0) d.inputs.push_back({unbound});
        if (ref.key == 0) return;
        const bool track = target && displayed(ref.key);
        if (track) d.inputs.push_back({ref.key, s.images->version(ref.key)});
        if (is_render_texture(ref.key)) {  // drawn as it is on the GPU: never pending
            if (s.textures) s.textures->forget(ref.key);
            s.copied.erase(ref.key);
            const rhi::TextureHandle rt = render_texture_handle(ref.key);
            for (auto& entry : s.screen_canvases) entry.second->set_external_image(ref.key, rt);
            if (s.canvas_hdr) s.canvas_hdr->set_external_image(ref.key, rt);
            return;
        }
        // a CPU runtime texture the painter drew is copied in place, once per pixel version for every document (manual 13, "Images")
        if (RuntimePixels rp; s.textures && runtime_texture_pixels(ref.key, rp)) {
            for (auto& entry : s.screen_canvases) entry.second->set_external_image(ref.key, {});
            if (s.canvas_hdr) s.canvas_hdr->set_external_image(ref.key, {});
            if (!displayed(ref.key)) return;
            note_shown(ref.key, src, shown_by);
            s.painted_images.push_back(ref.key);
            const InPlaceCopied now{texture_version(ref.key), rp.width, rp.height};
            if (const auto it = s.copied.find(ref.key); it != s.copied.end() && it->second == now) return;
            if (s.textures->stage_copy(ref.key, rp.width, rp.height, rp.bytes(), rp.rgba_float)) s.copied[ref.key] = now;
            else if (target) d.changed = true;
            return;
        }
        note_shown(ref.key, src, shown_by);
        s.painted_images.push_back(ref.key);
        const std::uint64_t version = s.images->version(ref.key);
        if (const auto known = d.uploaded.find(ref.key); known != d.uploaded.end() && known->second == version) return;
        ui::ImagePixels px;
        if (!s.images->resolve(src, ref, &px)) {
            if (s.textures) s.textures->forget(ref.key);
            s.copied.erase(ref.key);
            d.uploaded[ref.key] = version;
            return;
        }
        if (px.rgba.empty()) {  // its decode runs: the element keeps its last picture, a new one draws nothing
            if (s.textures) s.textures->await(ref.key);
            return;
        }
        canvas.update_image(ref.key, px.width, px.height, px.rgba);  // the canvases share the device's UI textures
        d.uploaded[ref.key] = s.images->version(ref.key);
        if (track) d.inputs.back().pixels = d.uploaded[ref.key];
    };
    // an Image paints its background as any element does, then its src over it
    d.doc->root().visit([&](ui::Element& e) {
        if (!e.style().background_image.empty()) image(e.style().background_image, &e);
        if (e.type() == "Image" && !e.attribute_view("src").empty()) image(ui::image_source(e), &e);
    });
    for (const std::uint64_t texture : s.painted) image(TextureSource(texture).view(), nullptr);
    canvas.sync_fonts();
}

bool uploading(const State& s, std::uint64_t key) {
    return !s.images->decoding(key) && (s.textures->pending(key) || s.textures->copy_pending(key));
}

bool needs_target_paint(Doc& d, const State& s, const renderer::Renderer& renderer) {
    if (d.changed || d.target_revision != renderer.drawable_texture_revision(d.panel.target_texture)) return true;
    if (d.waiting) {
        if (s.fonts->clock() == ui::GlyphClock::Fixed) return true;
        if (d.glyph_revision != s.fonts->revision() || d.glyph_recorded != s.fonts->ready_seq()) {
            d.glyph_revision = s.fonts->revision();
            d.glyph_recorded = s.fonts->ready_seq();
            if (d.extra_text_waiting || d.painter->text_became_ready()) return true;
        }
    }
    if (d.resolve_again || !d.inputs.empty()) {
        if (const auto assets = asset_stamp(); d.assets != assets) {
            d.assets = assets;
            if (d.resolve_again) return true;
            for (const PanelImage& image : d.inputs) if (s.images->reimported(image.key)) return true;
        }
    }
    for (const PanelImage& image : d.inputs) {
        if (image.pixels != s.images->version(image.key) || image.draw != renderer.drawable_texture_revision(image.key)) return true;
        if (image.uploading && !uploading(s, image.key)) return true;
    }
    return false;
}

// Keep layers of one target together and wake panels which sample a changed panel, also through another panel.
void select_targets(State& s, const renderer::Renderer& renderer) {
    auto& targets = s.target_docs;
    auto& keys = s.target_keys;
    keys.clear();
    for (Doc* d : targets) if (needs_target_paint(*d, s, renderer)) keys.push_back(d->panel.target_texture);
    if (keys.empty()) { targets.clear(); return; }
    const auto changed = [&](std::uint64_t key) { return std::ranges::find(keys, key) != keys.end(); };
    for (std::size_t before = 0; before != keys.size();) {
        before = keys.size();
        for (Doc* d : targets)
            if (!changed(d->panel.target_texture) && std::ranges::any_of(d->inputs, [&](const PanelImage& image) { return changed(image.key); }))
                keys.push_back(d->panel.target_texture);
    }
    std::erase_if(targets, [&](const Doc* d) { return !changed(d->panel.target_texture); });
}

// Draw a source before a panel which shows it. Keep document order for layers of one texture and for feedback.
void order_targets(State& s) {
    auto& docs = s.target_docs;
    for (std::size_t i = 0; i + 1 < docs.size(); ++i) {
        for (std::size_t j = i; j < docs.size(); ++j) {
            bool blocked = false;
            for (std::size_t k = i; k < docs.size() && !blocked; ++k) {
                const auto key = docs[k]->panel.target_texture;
                if (key == docs[j]->panel.target_texture) blocked = k < j;
                else blocked = std::ranges::any_of(docs[j]->inputs, [key](const PanelImage& image) { return image.key == key; });
            }
            if (blocked) continue;
            if (j != i) {
                const auto first = static_cast<std::ptrdiff_t>(i), next = static_cast<std::ptrdiff_t>(j);
                std::rotate(docs.begin() + first, docs.begin() + next, docs.begin() + next + 1);
                auto lists = s.target_lists.begin();
                std::rotate(lists + first, lists + next, lists + next + 1);
            }
            break;
        }
    }
}

namespace rg = rendergraph;

struct PanelTarget {
    rg::TextureId image;
    rhi::TextureHandle replacement;
    Doc* last = nullptr;
};

void copy_panel(rg::Graph& graph, rg::TextureId src, rg::TextureId dst) {
    rg::PassDesc copy;
    copy.name = "panel-copy";
    copy.reads = {{src, rg::Access::CopySource, {0, 1}}};
    copy.writes = {{dst, rg::Access::CopyDest, {0, 1}}};
    copy.execute = [src, dst](rg::PassContext& ctx) { ctx.list.copy_texture(ctx.texture(src), {}, ctx.texture(dst), {}); };
    (void)graph.add_pass(std::move(copy));
}

void record_panels(State& s, renderer::Renderer& renderer, bool mips) {
    auto& device = renderer.device();
    if (!s.panel_graph) s.panel_graph = std::make_unique<rg::Graph>(device);
    auto& graph = *s.panel_graph;
    graph.begin();
    std::map<std::uint64_t, PanelTarget> targets;
    const auto import = [&](std::uint64_t key) -> PanelTarget& {
        auto& t = targets[key];
        if (!t.image.valid()) {
            const auto view = renderer.render_texture_target(key);
            t.image = graph.import_texture(view.texture, *view.state, "panel-texture");
            graph.export_resource(t.image, rhi::ResourceState::ShaderRead, *view.state);
        }
        return t;
    };
    for (Doc* d : s.target_docs) import(d->panel.target_texture).last = d;
    const auto resize = [&](PanelTarget& t) {
        auto desc = graph.texture_desc(t.image);
        const auto levels = mips ? static_cast<std::uint32_t>(std::bit_width(std::max(desc.width, desc.height))) : 1u;
        if (levels == desc.mips || (levels > 1 && !renderer.render_texture_mips_ready(desc.format))) return false;
        desc.mips = levels;
        desc.name = "panel-texture";
        t.replacement = device.create_texture(desc);
        if (!t.replacement.valid()) return false;
        t.image = graph.import_texture(t.replacement, rhi::ResourceState::Common, desc.name);
        graph.export_resource(t.image, rhi::ResourceState::ShaderRead);
        return true;
    };
    // A tier change keeps level zero, including any previous layers of a panel without a clear.
    for (const auto key : s.change_levels) {
        auto& t = import(key);
        const auto old = t.image;
        if (!t.last && resize(t)) {
            copy_panel(graph, old, t.image);
            renderer.record_render_texture_mips(graph, t.image);
        }
    }
    auto& canvas = *s.canvas_hdr;
    rg::TextureId previous;
    for (std::size_t i = 0; i < s.target_docs.size(); ++i) {
        Doc& d = *s.target_docs[i];
        const auto key = d.panel.target_texture;
        auto& target = import(key);
        auto desc = graph.texture_desc(target.image);
        const auto pipeline = canvas.resolve_pipeline(desc.format);
        if (!pipeline.valid()) { d.changed = true; continue; }
        desc.name = "ui-linear-scratch";
        desc.format = rhi::Format::RGBA16Float;
        desc.mips = 1;
        desc.usage = rhi::TextureUsage::RenderTarget | rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless;
        const auto scratch = graph.create_texture(desc);
        rg::PassDesc draw;
        draw.name = "ui-linear-panel";
        rg::PassAttachment ink;
        ink.texture = scratch;
        ink.clear[3] = 0;
        draw.colors = {ink};
        // Every draw uses the same canvas stream. Its predecessor finishes recording before this one starts.
        if (previous.valid()) draw.reads.push_back({previous});
        std::vector<std::pair<std::uint64_t, rg::TextureId>> images;
        for (const auto& input : d.inputs) {
            if (!renderer.render_texture_target(input.key).texture.valid()) continue;
            const auto image = import(input.key).image;
            if (image.index != previous.index) draw.reads.push_back({image});
            images.emplace_back(input.key, image);
        }
        if (i == 0) draw.prologue = [&s](rg::PassContext& ctx) {
            if (!s.target_keys.empty()) s.textures->record_copies(ctx.list, s.target_keys);
            (void)s.textures->record(ctx.list, rhi::FrameUploads::Mode::Bounded);
        };
        draw.execute = [&canvas, &list = s.target_lists[i], images = std::move(images), w = desc.width, h = desc.height,
                        lw = static_cast<std::uint32_t>(d.doc->width()), lh = static_cast<std::uint32_t>(d.doc->height())](rg::PassContext& ctx) {
            for (const auto& [id, image] : images) canvas.set_external_image(id, ctx.texture(image));
            canvas.render(list, ctx.list, lw, lh, w, h);
        };
        (void)graph.add_pass(std::move(draw));
        const auto old = target.image;
        if (target.last == &d) (void)resize(target);
        const auto output = target.image;
        const auto clear = ui::Color::rgba(d.panel.clear_r, d.panel.clear_g, d.panel.clear_b, d.panel.clear_a);
        rg::TextureId behind;
        rg::PassDesc resolve;
        resolve.name = "ui-linear-resolve";
        resolve.reads = {{scratch}};
        if (!d.panel.clear) {
            behind = old;
            if (old.index == output.index) {
                auto copy = graph.texture_desc(old);
                copy.name = "ui-linear-behind";
                copy.mips = 1;
                copy.usage = rhi::TextureUsage::CopyDest | rhi::TextureUsage::Sampled | rhi::TextureUsage::Bindless;
                behind = graph.create_texture(copy);
                copy_panel(graph, old, behind);
            }
            resolve.reads.push_back({behind});
        }
        rg::PassAttachment attachment;
        attachment.texture = output;
        attachment.load = rhi::LoadOp::DontCare;
        resolve.colors = {attachment};
        resolve.execute = [&canvas, pipeline, scratch, behind, clear](rg::PassContext& ctx) {
            canvas.resolve_linear(ctx.list, pipeline, ctx.texture(scratch), behind.valid() ? ctx.texture(behind) : rhi::TextureHandle{}, clear);
        };
        (void)graph.add_pass(std::move(resolve));
        if (target.last == &d) renderer.record_render_texture_mips(graph, output);
        previous = output;
    }
    for (int q = 0; q < static_cast<int>(rhi::QueueType::Count); ++q) {
        const auto queue = static_cast<rhi::QueueType>(q);
        graph.wait_for(queue, std::max({device.submitted_value(queue), renderer.camera_submitted(queue), renderer.ordered_after(queue)}));
    }
    if (graph.compile()) {
        graph.execute();
        s.targets_submitted = graph.submitted(rhi::QueueType::Graphics);
    } else {
        core::emit(core::Severity::Error, "script-ui", "the texture panel graph failed to compile, check the panel inputs");
    }
    for (const auto& [key, t] : targets) {
        if (t.replacement.valid() && (!s.targets_submitted || !renderer.replace_panel_texture(key, t.replacement))) {
            device.destroy(t.replacement);
            if (t.last) t.last->changed = true;
        }
    }
    if (s.targets_submitted) renderer.order_after(rhi::QueueType::Graphics, s.targets_submitted);
    for (Doc* d : s.target_docs) {
        if (!s.targets_submitted) { d->changed = true; continue; }
        renderer.render_texture_written(d->panel.target_texture);
        for (PanelImage& image : d->inputs) {
            image.draw = renderer.drawable_texture_revision(image.key);
            image.uploading = uploading(s, image.key);
        }
    }
    for (Doc* d : s.target_docs) d->target_revision = s.targets_submitted ? renderer.drawable_texture_revision(d->panel.target_texture) : 0;
}

void draw_targets(const renderer::RenderSettings* scene, std::uint64_t preview_world) {
    State& s = state();
    s.targets_submitted = 0;
    if (s.panel_graph) s.panel_graph->rest();
    renderer::Renderer* r = host().renderer;
    if (r == nullptr) return;
    auto& drawn = s.target_docs;
    drawn.clear();
    for (Doc* d : s.target_order) {
        if (d->surface ? (!d->panel_visible || d->surface != (scene ? preview_world : s.panel_world)) : scene != nullptr) continue;
        const auto& root = d->doc->root().style();
        if (root.display == ui::Display::None || root.visibility == ui::Visibility::Hidden) {
            d->changed = true;
            continue;
        }
        drawn.push_back(d);
    }
    auto& panels = s.target_lists;
    if (drawn.empty() || !r->device().takes_work() || !ensure_hdr_canvas()) { panels.clear(); return; }
    if (r->has_staged_texture_ops()) render_apply_staged(*r);
    const bool mips = (scene ? *scene : render_settings_bound()).world_panel_mips;
    s.change_levels.clear();
    std::erase_if(drawn, [&](Doc* d) {
        const auto target = r->render_texture_target(d->panel.target_texture);
        if (!target.texture.valid()) { d->changed = true; return true; }
        const auto desc = r->device().texture_desc(target.texture);
        if (!s.canvas_hdr->resolve_pipeline(desc.format).valid()) { d->changed = true; return true; }
        if (std::max(target.width, target.height) > 1 && (desc.mips > 1) != mips)
            s.change_levels.push_back(d->panel.target_texture);
        return false;
    });
    if (drawn.empty()) return;
    std::optional<ui::PictureScope> picture;
    if (s.picture_frame) picture.emplace();
    const bool uploads = std::ranges::any_of(drawn, [](const Doc* d) { return std::ranges::any_of(d->inputs, &PanelImage::uploading); });
    const bool waiting = uploads || std::ranges::any_of(drawn, &Doc::waiting);
    if (!waiting) {
        select_targets(s, *r);
        if (drawn.empty() && s.change_levels.empty()) return;
    }
    settle_fonts();
    s.canvas_hdr->sync_fonts();
    rhi::Device& dev = *host().device;
    // A letter's upload advances the readiness stamp the painter reads, before the graph is declared.
    if (uploads || s.textures->glyphs_pending()) {
        if (s.fonts->clock() == ui::GlyphClock::Fixed || s.unbounded_uploads || jage::scripting::host_clock() >= 0) s.textures->settle();
        else {
            auto* cl = dev.create_command_list(rhi::QueueType::Graphics, "ui-pending-uploads");
            if (!cl) return;
            cl->begin();
            (void)s.textures->record(*cl, rhi::FrameUploads::Mode::Bounded);
            cl->end();
            for (int q = 0; q < static_cast<int>(rhi::QueueType::Count); ++q) {
                const auto queue = static_cast<rhi::QueueType>(q);
                const auto prior = std::max({dev.submitted_value(queue), r->camera_submitted(queue), r->ordered_after(queue)});
                if (prior) dev.queue_wait(rhi::QueueType::Graphics, queue, prior);
            }
            rhi::CommandList* lists[] = {cl};
            r->order_after(rhi::QueueType::Graphics, dev.submit(rhi::QueueType::Graphics, lists));
            dev.destroy_command_list(cl);
        }
    }
    if (waiting) select_targets(s, *r);
    if (drawn.empty() && s.change_levels.empty()) return;
    s.canvas_hdr->begin_frame();
    panels.resize(drawn.size());
    for (std::size_t i = 0; i < drawn.size(); ++i) paint(*drawn[i], *s.canvas_hdr, panels[i]);
    order_targets(s);
    settle_images();
    s.target_keys.clear();
    for (const ui::DrawList& p : panels)
        for (const ui::DrawBatch& batch : p.batches())
            if (batch.texture != 0 && s.textures->in_place(batch.texture)) s.target_keys.push_back(batch.texture);
    record_panels(s, *r, mips);
}

std::uint64_t ui_targets_value() noexcept { return state().targets_submitted; }

void ui_prepare_screen(std::uint32_t format) {
    State& s = state();
    s.screen_sizes.clear();
    const auto f = static_cast<rhi::Format>(format);
    if (!ensure_screen_canvas(f) || !ensure_hdr_canvas()) { s.screen.clear(); return; }
    s.canvas->begin_frame();
    // a picture of the frame takes its text whole on any clock: its glyphs settle and draw in this paint
    std::optional<ui::PictureScope> picture;
    if (s.picture_frame) picture.emplace();
    settle_fonts();
    s.canvas->sync_fonts();  // a set this device has not seen yet: its glyphs wait for their bands in this paint
    s.texts_painted = s.texts_waiting = s.text_glyphs = 0;
    for (const std::uint64_t id : s.order) {
        Doc* d = doc(id);
        if (d == nullptr) continue;
        if (!screen(d)) continue;
        if (s.screen_sizes.size() == s.screen.size()) s.screen.emplace_back();
        paint(*d, *s.canvas, s.screen[s.screen_sizes.size()]);
        s.texts_painted += d->painter->texts_painted();
        s.texts_waiting += d->painter->texts_waiting();
        s.text_glyphs += d->painter->glyphs_drawn();
        // the document lays out at the screen size over its scale, the canvas maps it onto the whole target
        s.screen_sizes.push_back({static_cast<std::uint32_t>(d->doc->width()), static_cast<std::uint32_t>(d->doc->height())});
    }
    s.screen.resize(s.screen_sizes.size());  // the lists keep their memory from frame to frame, a closed panel's goes
    s.canvas->sync_fonts();  // glyphs placed while no document paints (a prefetch) still reach the device
    settle_images();
}

void ui_record_screen_uploads(rhi::CommandList& cl) {
    State& s = state();
    if (s.textures) (void)s.textures->record(cl, rhi::FrameUploads::Mode::Bounded);
}

void ui_set_unbounded_uploads(bool on) { state().unbounded_uploads = on; }
void ui_set_sdf_size(float size) {
    State& s = state();
    s.system_font.pixel_size = size > 0 ? size : ui::kDefaultFaceSdfSize;
    s.font_size = size > 0 ? size : 32;
}

void ui_set_system_font_weights(bool real) {
    State& s = state();
    s.system_font.real_weights = real;
    if (s.fonts) (void)ui::add_system_font(*s.fonts, s.system_font);
}

void ui_set_image_copy_limits(std::uint64_t copy_bytes_per_frame, std::uint64_t staging_bytes) {
    State& s = state();
    s.copy_limits = ui::ImageCopyLimits{copy_bytes_per_frame, staging_bytes};
    if (s.textures) s.textures->set_copy_limits(s.copy_limits);
}
void ui_set_picture_frame(bool on) {
    State& s = state();
    s.picture_frame = on;
    if (!on || !s.texts_awaited) return;  // else the picture is to be whole
    s.texts->read.wait(false, std::memory_order_acquire);
    take_texts();
}

// Each image still pending once: a held or running decode can also wait as an awaited upload of the same key.
static std::vector<std::uint64_t> pending_image_keys() {
    const State& s = state();
    std::vector<std::uint64_t> keys;
    s.images->decoding_keys(keys);
    if (s.textures) s.textures->pending_keys(keys);
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

std::vector<std::string> ui_images_pending_list() {
    const State& s = state();
    std::vector<std::string> out;
    for (const std::uint64_t key : pending_image_keys()) {
        if (const auto it = s.image_names.find(key); it != s.image_names.end()) { out.push_back(it->second); continue; }
        char hex[24];
        std::snprintf(hex, sizeof hex, "image %016llx", static_cast<unsigned long long>(key));
        out.emplace_back(hex);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string ui_images_pending_names() {
    const std::vector<std::string> names = ui_images_pending_list();
    std::string out;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i == kUiImagesNamed) { out += ", and " + std::to_string(names.size() - i) + " more"; break; }
        out += (i == 0 ? "" : ", ") + names[i];
    }
    return out;
}

UiImageStats ui_image_stats() {
    const State& s = state();
    UiImageStats st;
    st.decoded_on_frame = s.images->decoded_on_frame();
    st.decoded_off_frame = s.images->decoded_off_frame();
    st.decodes_started = s.images->decodes_started();
    st.decoding = s.images->decodes_in_flight();
    st.uploads_pending = s.textures ? s.textures->pending() : 0;
    st.images_pending = st.decoding + (s.textures ? s.textures->count_pending([&](std::uint64_t key) { return !s.images->decoding(key); }) : 0);
    st.images_uploaded = s.textures ? s.textures->uploaded() : 0;
    if (s.textures) {
        const ui::DeviceTextures::ImageCopies& c = s.textures->image_copies();
        st.image_copies = c.copies;
        st.image_copy_bytes = c.bytes;
        st.image_copies_deferred = c.deferred;
        st.image_repaints_skipped = c.skipped;
        st.image_textures_made = c.textures_made;
        st.image_staging_bytes = c.staging_bytes;
        st.image_staging_buffers = c.staging_buffers;
    }
    st.arrival_relayouts = s.arrival_relayouts;
    for (const auto& [key, shown] : s.shown_images) st.image_sources += shown.sources.size();
    return st;
}

void ui_draw_screen(rhi::CommandList& cl, std::uint32_t width, std::uint32_t height) {
    State& s = state();
    if (!s.canvas || !s.canvas->valid()) return;
    // each panel's layout stretched over the whole target: a panel that scales with the screen lays out smaller or larger than it
    for (std::size_t i = 0; i < s.screen.size(); ++i) s.canvas->render(s.screen[i], cl, s.screen_sizes[i][0], s.screen_sizes[i][1], width, height);
}

void ui_release_device() {
    State& s = state();
    s.canvas = nullptr;
    s.screen_canvases.clear();
    s.panel_graph.reset();
    s.canvas_hdr.reset();
    s.made_canvases.reset();
    s.canvas_device = nullptr;
    s.textures.reset();
}

void ui_cancel_mouse_pointers() {
    State& s = state();
    for (Owner& o : s.owners) if (o.pointer == 0) o.held = false;
    const std::vector<std::uint64_t> ids = s.order;
    for (const std::uint64_t id : ids) {
        if (Doc* d = doc(id); screen(d) || panel_input(d)) {
            d->doc->pointer_cancel(0);
            d->mouse_buttons = 0;
            d->last_x = d->last_y = kPointerAway;
        }
    }
}

void ui_reset() {
    State& s = state();
    s.released_reported.clear();
    s.warned_issues = std::make_shared<std::unordered_set<std::string>>();
    s.previews.clear();
    s.surfaces.clear();
    s.panel_world = s.panel_focus = 0;
    s.hand = {};
    s.labels.clear();
    s.label_world = 0;
    s.docs.clear();
    s.closed.clear();
    s.panels.clear();
    s.order.clear();
    s.target_order.clear();
    s.frame_order.clear();
    s.claims.clear();
    s.claimed_frame = s.routed_frame = ~std::uint64_t{0};
    s.owners = {};
    s.focus_visible = true;
    s.navigation = {};
    s.roots.clear();
    std::vector<std::uint64_t> held;
    for (std::uint32_t i = 1; i < s.slots.size(); ++i) if (s.slots[i].owned) held.push_back(encode(i, s.slots[i].generation));
    for (std::uint64_t h : held) if (Slot* sl = slot(h)) sl->owned.reset();
    ui_release_device();
    s.screen.clear();
    s.screen_sizes.clear();
    s.shown_images.clear();
    s.image_names.clear();
    s.sweeps = 0;
    s.painted_images.clear();
    s.target_lists.clear();
    s.target_docs.clear();
    s.reported_pending.clear();
    ui::reset_glyph_sets();
    ui::clear_ui_sound_cache();
    ui_documents_reset();
}

// A font C# loaded at run time: a face after the set's faces, or the one the same family and bytes gave before, with one user more.
std::uint32_t font_add(const char* family, std::uint32_t family_length, const std::uint8_t* bytes, std::uint32_t size) {
    if (bytes == nullptr || size == 0) return 0;
    const std::string_view name = view(family, family_length);
    const std::shared_ptr<ui::FontSet> set = fonts();
    std::string error;
    const std::size_t face = set->hold_font(name, std::span<const std::uint8_t>(bytes, size), state().font_size, error);
    if (face == static_cast<std::size_t>(-1)) {
        core::emit(core::Severity::Warning, "script-ui", "font " + std::string(name) + ": " + error);
        return 0;
    }
    return static_cast<std::uint32_t>(face) + 1;
}

std::int32_t font_release(std::uint32_t face) {
    const std::shared_ptr<ui::FontSet>& set = state().fonts;
    return set != nullptr && face != 0 && set->release_font(face - 1) ? 1 : 0;
}

std::int32_t font_language_order(const char* language, std::uint32_t length, const std::uint32_t* faces, std::uint32_t count) {
    const std::shared_ptr<ui::FontSet> set = fonts();
    std::vector<std::size_t> order;
    order.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        if (faces == nullptr || faces[i] == 0 || faces[i] > set->count()) return 0;
        order.push_back(faces[i] - 1);
    }
    set->set_language_order(view(language, length), std::move(order));
    return 1;
}

// A theme's clip below the bound project, named here and read by the load.
static ui::UiSoundLoad project_ui_sound(std::string_view ref) {
    if (ref.starts_with("asset:")) ref.remove_prefix(6);
    return {[project = project_folder(), ref = std::string(ref)](std::string& error) { return audio::load_clip_ref(project, ref, audio::ClipPolicy{}, error); }, jage::scripting::fixed_clock()};
}

namespace {
ui::WorldFonts world_fonts(renderer::Renderer& renderer, bool terms) {
    const std::lock_guard lock(services_mutex());
    return {fonts(), pages_for(renderer.device()), terms ? project_localization() : nullptr, terms ? project_localization_loads() : 0};
}

void world_text_extension(renderer::Renderer& r, bool attach) {
    static std::mutex mutex;
    static std::map<renderer::Renderer*, std::unique_ptr<renderer::ProceduralSource>> sources;
    const std::lock_guard lock(mutex);
    if (attach) {
        auto& source = sources[&r];
        source = ui::world_text_source(r, &world_fonts);
        r.add_procedural_source(source.get());
        const std::lock_guard panel_lock(panel_mutex);
        auto& panels = panel_sources[&r];
        panels = ui::PanelRenderer::make(r);
        r.add_procedural_source(panels.get());
    } else if (auto it = sources.find(&r); it != sources.end()) {
        r.remove_procedural_source(it->second.get());
        sources.erase(it);
        const std::lock_guard panel_lock(panel_mutex);
        r.remove_procedural_source(panel_sources.at(&r).get());
        panel_sources.erase(&r);
    }
}
[[maybe_unused]] const bool world_text_registered = (renderer::register_renderer_extension(&world_text_extension), true);

void world_text_set(JageWorld* world, std::uint64_t entity, const char* text, std::uint32_t length) {
    if (world) ui::set_world_text(scripting::world_of(world), ecs::Entity::from_id(entity), view(text, length));
}
void world_text_measure(const void* component, std::uint32_t size, const char* text, std::uint32_t length, float* wh) {
    if (!wh) return;
    wh[0] = wh[1] = 0;
    if (!component || size != sizeof(ui::WorldText)) return;
    ui::WorldText style;
    std::memcpy(&style, component, sizeof(style));
    const auto terms = style.term.term ? project_localization() : nullptr;
    const auto box = ui::measure_world_text(style, view(text, length), *fonts(), terms ? terms->current_language() : std::string_view{});
    wh[0] = box.x;
    wh[1] = box.y;
}
}  // namespace

void fill_ui(JageApi& t) {
    t.ui_label_document = serialized<&label_document>();
    t.ui_label_element = serialized<&label_element>();
    t.ui_label_text = serialized<&label_text>();
    t.ui_label_attach = serialized<&label_attach>();
    t.ui_label_move = serialized<&label_move>();
    t.ui_label_detach = serialized<&label_detach>();
    t.ui_label_state = serialized<&label_state>();
    t.ui_label_keep = serialized<&label_keep>();
    t.ui_label_release = serialized<&label_release>();
    t.ui_label_settle = serialized<&label_settle>();
    t.ui_panel_raycast = serialized<&panel_raycast>();
    t.ui_panel_pointer = serialized<&panel_pointer>();
    t.ui_panel_focus = serialized<&panel_focus>();
    t.ui_world_text_set = serialized<&world_text_set>();
    t.ui_world_text_measure = serialized<&world_text_measure>();
    ui::set_ui_sound_asset_resolver(&project_ui_sound);
    t.ui_attach = serialized<&ui_attach>();
    t.ui_document_create = serialized<&doc_create>();
    t.ui_document_destroy = serialized<&doc_destroy>();
    t.ui_document_root = serialized<&doc_root>();
    t.ui_document_of = serialized<&doc_of_element>();
    t.ui_document_load = serialized<&doc_load>();
    t.ui_document_add_style = serialized<&doc_add_style>();
    t.ui_document_replace_style = serialized<&doc_replace_style>();
    t.ui_document_remove_style = serialized<&doc_remove_style>();
    t.ui_document_issues = serialized<&scripting::TextCalls<&doc_issues>::copy>();
    t.ui_document_issues_snapshot = serialized<&scripting::TextCalls<&doc_issues>::snapshot>();
    t.ui_document_set_size = serialized<&doc_set_size>();
    t.ui_document_set_panel = serialized<&doc_set_panel>();
    t.ui_document_panel = serialized<&doc_panel>();
    t.ui_document_update = serialized<&doc_update>();
    t.ui_document_all_text_drawn = serialized<&doc_all_text_drawn>();
    t.ui_document_pointer = serialized<&doc_pointer>();
    t.ui_document_key = serialized<&doc_key>();
    t.ui_document_text = serialized<&doc_text>();
    t.ui_document_pick = serialized<&doc_pick>();
    t.ui_document_focused = serialized<&doc_focused>();
    t.ui_document_set_data = serialized<&doc_set_data>();
    t.ui_document_set_value = serialized<&doc_set_value>();
    t.ui_document_data = serialized<&scripting::TextCalls<&doc_data>::copy>();
    t.ui_document_data_snapshot = serialized<&scripting::TextCalls<&doc_data>::snapshot>();
    t.ui_document_bind_component = serialized<&doc_bind_component>();
    t.ui_document_unbind_component = serialized<&doc_unbind_component>();
    t.ui_document_set_language = serialized<&doc_set_language>();
    t.ui_document_render = serialized<&doc_render>();
    t.ui_element_create = serialized<&el_create>();
    t.ui_element_release = serialized<&el_release>();
    t.ui_element_alive = serialized<&el_alive>();
    t.ui_element_set_user = serialized<&el_set_user>();
    t.ui_element_user = serialized<&el_user>();
    t.ui_element_type = serialized<&scripting::TextCalls<&el_type>::copy>();
    t.ui_element_type_snapshot = serialized<&scripting::TextCalls<&el_type>::snapshot>();
    t.ui_element_parent = serialized<&el_parent>();
    t.ui_element_child_count = serialized<&el_child_count>();
    t.ui_element_child = serialized<&el_child>();
    t.ui_element_index = serialized<&el_index>();
    t.ui_element_insert = serialized<&el_insert>();
    t.ui_element_remove = serialized<&el_remove>();
    t.ui_element_clear = serialized<&el_clear>();
    t.ui_element_text = serialized<&scripting::TextCalls<&el_text>::copy>();
    t.ui_element_text_snapshot = serialized<&scripting::TextCalls<&el_text>::snapshot>();
    t.ui_element_set_text = serialized<&el_set_text>();
    t.ui_element_name = serialized<&scripting::TextCalls<&el_name>::copy>();
    t.ui_element_name_snapshot = serialized<&scripting::TextCalls<&el_name>::snapshot>();
    t.ui_element_set_name = serialized<&el_set_name>();
    t.ui_element_has_class = serialized<&el_has_class>();
    t.ui_element_set_class = serialized<&el_set_class>();
    t.ui_element_classes = serialized<&scripting::TextCalls<&el_classes>::copy>();
    t.ui_element_classes_snapshot = serialized<&scripting::TextCalls<&el_classes>::snapshot>();
    t.ui_element_set_style = serialized<&el_set_style>();
    t.ui_element_inline_style = serialized<&scripting::TextCalls<&el_inline_style>::copy>();
    t.ui_element_inline_style_snapshot = serialized<&scripting::TextCalls<&el_inline_style>::snapshot>();
    t.ui_element_custom_style = serialized<&scripting::TextCalls<&el_custom_style>::copy>();
    t.ui_element_custom_style_snapshot = serialized<&scripting::TextCalls<&el_custom_style>::snapshot>();
    t.ui_element_style = serialized<&el_style>();
    t.ui_element_state = serialized<&el_state>();
    t.ui_element_set_state = serialized<&el_set_state>();
    t.ui_element_attribute = serialized<&scripting::TextCalls<&el_attribute>::copy>();
    t.ui_element_attribute_snapshot = serialized<&scripting::TextCalls<&el_attribute>::snapshot>();
    t.ui_element_set_attribute = serialized<&el_set_attribute>();
    t.ui_element_value = serialized<&el_value>();
    t.ui_element_set_value = serialized<&el_set_value>();
    t.ui_element_layout = serialized<&el_layout>();
    t.ui_element_measure_text = serialized<&el_measure_text>();
    t.ui_element_set_scroll = serialized<&el_set_scroll>();
    t.ui_element_scroll_to = serialized<&el_scroll_to>();
    t.ui_element_query = serialized<&el_query>();
    t.ui_element_query_snapshot = serialized<&ui_element_query_snapshot>();
    t.ui_element_listen = serialized<&el_listen>();
    t.ui_element_focus = serialized<&el_focus>();
    t.ui_element_repaint = serialized<&el_repaint>();
    t.ui_element_bring_to_front = serialized<&el_bring_to_front>();
    t.ui_element_send = serialized<&el_send>();
    t.ui_element_set_image = serialized<&el_set_image>();
    t.ui_paint_path = serialized<&paint_path>();
    t.ui_paint_mesh = serialized<&paint_mesh>();
    t.ui_paint_vector = serialized<&paint_vector>();
    t.ui_element_background = serialized<&scripting::TextCalls<&el_background>::copy>();
    t.ui_element_background_snapshot = serialized<&scripting::TextCalls<&el_background>::snapshot>();
    t.ui_element_capture_pointer = serialized<&el_capture>();
    t.ui_element_has_pointer_capture = serialized<&el_has_capture>();
    t.ui_document_pointer_id = serialized<&doc_pointer_id>();
    t.ui_element_blur = serialized<&el_blur>();
    t.ui_element_convert_point = serialized<&el_convert>();
    t.ui_element_listen_trickle = serialized<&el_listen_trickle>();
    t.ui_document_key_event = serialized<&doc_key_event>();
    t.ui_element_list_configure = serialized<&el_list_configure>();
    t.ui_element_list_info = serialized<&el_list_info>();
    t.ui_element_list_refresh = serialized<&el_list_refresh>();
    t.ui_element_list_select = serialized<&el_list_select>();
    t.ui_element_list_scroll = serialized<&el_list_scroll>();
    t.ui_element_list_row = serialized<&el_list_row>();
    t.ui_document_sorting_order = serialized<&doc_order>();
    t.ui_document_modal = serialized<&doc_modal>();
    t.ui_paint_text = serialized<&paint_text>();
    t.input_glyph_text = serialized<&glyph_text>();
    t.input_glyph_native_key = serialized<&glyph_native_key>();
    t.input_glyph_set_builtin = serialized<&glyph_set_builtin>();
    t.input_glyph_set_use = serialized<&glyph_set_use>();
    t.ui_paint_glyph = serialized<&paint_glyph>();
    t.ui_document_set_name = serialized<&doc_set_name>();
    t.ui_element_caret = serialized<&el_caret>();
    t.ui_element_flex_direction = serialized<&el_flex_direction>();
    t.ui_element_selection = serialized<&el_selection>();
    t.ui_element_navigate = serialized<&el_navigate>();
    t.ui_element_cancel = serialized<&el_cancel>();
    t.ui_document_set_safe_insets = serialized<&doc_set_safe_insets>();
    t.ui_document_safe_area = serialized<&doc_safe_area>();
    t.ui_element_list_view = serialized<&el_list_view>();
    t.ui_font_add = serialized<&font_add>();
    t.ui_font_release = serialized<&font_release>();
    t.ui_element_mark_field_wrapper = serialized<&el_mark_field_wrapper>();
    t.ui_font_language_order = serialized<&font_language_order>();
    fill_ui_documents(t);
}

void ui_profile_texts(ui::FontSet& fonts, std::size_t& texts, std::size_t& bytes) {
    for (const auto& [id, d] : state().docs)
        for (const ui::Element* e : ui::profiled_texts(d->doc->root())) { ++texts; bytes += e->display_text().size(); (void)ui::layout_text(e->display_text(), d->painter->text_style_of(*e, ui::text_wrap_width(*e)), fonts); }
}

std::shared_ptr<ui::FontSet> ui_font_set() { return fonts(); }
std::shared_ptr<ui::FontSet> ui_font_set_if_ready() { return state().fonts; }

void ui_passive(std::uint64_t id) {
    if (auto* d = doc(id)) d->passive = true;
}

ui::Document* ui_document_by_id(std::uint64_t id) {
    Doc* d = doc(id);
    return d != nullptr ? d->doc.get() : nullptr;
}

std::uint64_t ui_document_sequence(std::uint64_t id) {
    Doc* d = doc(id);
    return d != nullptr ? d->sequence : 0;
}

void ui_document_set_sequences(std::span<const std::pair<std::uint64_t, std::uint64_t>> documents) {
    for (const auto& [id, sequence] : documents) if (Doc* d = doc(id)) d->sequence = sequence;
    sort_documents();
}

std::string ui_markup() {
    std::string out;
    for (const auto& [id, d] : state().docs) out += ui::serialize_markup(d->doc->root());
    return out;
}

std::string ui_dump() {
    std::string out;
    for (const auto& [id, d] : state().docs) {
        char head[96];
        std::snprintf(head, sizeof head, "document %llu %gx%g\n", static_cast<unsigned long long>(id), static_cast<double>(d->doc->width()), static_cast<double>(d->doc->height()));
        out += head;
        out += d->doc->dump();
    }
    return out;
}

void ui_images_reset() { state().images->reset(); }

void ui_project_bound(bool look) {
    ui_images_reset();
    drop_texts();
    State& s = state();
    s.project_fonts_due = true;
    s.texts_beside = false;
    s.font_reads.clear();
    for (auto& [path, known] : s.project_fonts) known.relative.clear();
    if (s.fonts && !host().project.empty() && s.glyph_project != project_folder()) take_glyph_sets(s, nullptr);
    if (look) ui_project_fonts();
}

std::shared_ptr<ProjectTexts> ui_texts_to_read() {
    State& s = state();
    auto t = std::make_shared<ProjectTexts>();
    t->folder = project_folder();
    t->font_size = s.font_size;
    t->root = project_root();
    if (!host().project_shaders && host().assets) t->shader_manifest = host().assets->manifest_snapshot();
    t->sets = s.fonts ? s.glyph_sets : std::make_shared<ui::ProjectGlyphSets>(t->folder, ui::engine_font_directory());
    for (ProjectFont& f : asset_project_fonts())
        if (!s.fonts || !s.project_fonts.contains(f.path)) t->fonts.push_back(ProjectTexts::Font{std::move(f.family), std::move(f.path), {}, {}, {}, false, {}});
    s.texts = t;
    s.texts_awaited = s.texts_beside = true;
    loc_await();
    return t;
}

bool ui_late_fonts() {
    const State& s = state();
    return s.fonts && s.texts_beside && s.project_fonts_due && !s.texts_awaited && host().assets != nullptr && fonts_can_be_looked_up();
}

// A font file and its page set from the pack or the cache; any thread.
static void read_font(ProjectTexts::Font& f, ui::ProjectGlyphSets& sets, float size) {
    JAGE_PROFILE_ZONE("ui.font_read", "script-ui");
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(f.path, bytes)) { f.error = "cannot read " + f.path; return; }
    auto font = std::make_shared<assets::Font>();
    if (!font->load(bytes, f.error)) return;
    f.hash = core::sha256(bytes);
    const assets::GlyphPageParams params{size, ui::default_sdf_radius(size), ui::FontFace().color_pixel_size, assets::kGlyphPageSize, {}};
    f.has_set = sets.set_for(f.path, *font, f.hash, f.set, params);
    f.font = std::move(font);
}

void drop_texts() {
    State& s = state();
    s.texts.reset();
    if (std::exchange(s.texts_awaited, false)) loc_reset();
}

// The window's thread takes what was read; a read of another project's texts is dropped.
void take_texts() {
    State& s = state();
    s.texts_awaited = false;
    if (s.texts == nullptr) return;
    if (s.texts->folder != project_folder()) {
        s.texts.reset();
        loc_reset();
        return;
    }
    if (s.texts->shaders) host().project_shaders = std::move(s.texts->shaders);
    loc_take(std::move(s.texts->terms));
    ui_project_fonts();
}

void ui_project_fonts() {
    State& s = state();
    if (!s.fonts) return;  // fonts() adds them when it makes the set
    s.project_fonts_due = !fonts_can_be_looked_up();
    const std::shared_ptr<ProjectTexts> read = s.texts_awaited ? nullptr : std::exchange(s.texts, nullptr);
    s.font_stamp = {};
    for (auto& [family, path, relative] : asset_project_fonts()) {
        if (const auto it = s.project_fonts.find(path); it != s.project_fonts.end()) { it->second.relative = relative; continue; }
        // a project font is never read inside a layout: in a window a job reads it, elsewhere it is read here
        ProjectTexts::Font here{std::move(family), path, {}, {}, {}, false, {}};
        ProjectTexts::Font* f = &here;
        if (read != nullptr) if (const auto it = std::ranges::find(read->fonts, path, &ProjectTexts::Font::path); it != read->fonts.end()) f = &*it;
        if (f == &here && s.texts_beside) { s.project_fonts_due = true; continue; }
        if (f == &here) read_font(here, *s.glyph_sets, s.font_size);
        if (f->font == nullptr) { core::emit(core::Severity::Warning, "script-ui", "font " + path + ": " + f->error); continue; }
        const std::size_t index = s.fonts->add_font(f->family, std::move(f->font), s.font_size);
        ui::FontFace& face = s.fonts->face(index);
        face.set_font_hash(f->hash);
        face.set_source_path(path);
        s.fonts->note_late_face();
        s.project_fonts.emplace(path, ProjectFace{index, relative});
        std::string error;
        if (f->has_set && !face.adopt_pages(f->set, error) && !error.empty())
            core::emit(core::Severity::Warning, "script-ui", "the glyph pages of " + path + " are not taken: " + error);
    }
}

}  // namespace jage::scripting::bindings::detail

namespace jage::scripting::bindings {

std::size_t ui_element_handles() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::state().index.size();
}

ui::WorldFonts ui_scene_fonts(renderer::Renderer& renderer) { return detail::world_fonts(renderer, true); }
core::json::Value ui_world_pick(ecs::World& world, const renderer::ExtractedCamera& camera, std::uint32_t width, std::uint32_t height, schema::Vec2 point) {
    const std::lock_guard lock(detail::services_mutex());
    using core::json::Value;
    ui::PanelView view(world);
    view.gather_panels(camera);
    physics::sync(world);
    ui::WorldPanelHit hit;
    const auto ray = renderer::screen_point_to_ray(camera.camera, camera.world, width, height, point);
    const bool found = ui::pick_world_panel(world, view.surfaces(), ray, 0, hit);
    std::string element;
    if (found) {
        if (auto* d = detail::doc(detail::ui_document_of_entity(world, hit.entity))) {
            if (!d->laid_out) {
                detail::size_panel(*d, *view.find(hit.entity), 1, 0);
                (void)d->update(0);
                d->laid_out = true;
            }
            if (auto* el = ui::pick(d->doc->root(), hit.x, hit.y)) element = el->name();
        }
    }
    return Value(core::json::Object{{"hit", Value(found)}, {"blocked", Value(hit.blocked)}, {"entity", Value(std::to_string(hit.entity.id()))},
                                    {"element", Value(element)}, {"x", Value(static_cast<double>(hit.x))}, {"y", Value(static_cast<double>(hit.y))},
                                    {"distance", Value(static_cast<double>(hit.distance))}});
}

void ui_release_scene_canvases(rhi::Device& device) {
    const std::lock_guard lock(detail::services_mutex());
    if (detail::host().device != &device && detail::state().canvas_device == &device) detail::ui_release_device();
}

void ui_scene_panels(renderer::Renderer& renderer, ecs::World& world, const renderer::RenderSettings& settings) {
    const std::lock_guard lock(detail::services_mutex());
    auto& host = detail::host();
    auto* previous = std::exchange(host.renderer, &renderer);
    auto* device = std::exchange(host.device, &renderer.device());
    if (detail::prepare_panels(world, settings, true)) detail::draw_targets(&settings, world.id());
    host.device = device;
    host.renderer = previous;
}

core::json::Value ui_world_stats(ecs::World* world, const ui::LabelLayer* preview) {
    const std::lock_guard lock(detail::services_mutex());
    const auto& all = detail::state().labels;
    auto it = world ? all.find(world->id()) : all.end();
    const auto* layer = preview ? preview : it != all.end() ? it->second.layer.get() : nullptr;
    const auto s = layer ? layer->stats() : ui::LabelLayer::Stats{};
    using core::json::Value;
    const auto count = [](std::uint32_t n) { return Value(static_cast<std::int64_t>(n)); };
    const auto* source = detail::panel_source(detail::host().renderer);
    std::uint32_t texts = 0;
    if (world) {
        ecs::Query signs(*world, ecs::QueryDesc{{ecs::type_id<ui::WorldText>()}, {}, {}, {}, false});
        for (auto& chunk : signs.chunks()) {
            const auto values = chunk.get_read<ui::WorldText>();
            for (std::uint32_t i = 0; i < chunk.count; ++i) if (chunk.enabled(i) && values[i].enabled) ++texts;
        }
    }
    const auto& views = world && detail::state().panel_world == world->id() ? detail::state().surfaces : detail::state().previews;
    const auto panels = world ? views.find(world->id()) : views.end();
    const auto visible = panels == views.end() ? 0u : static_cast<std::uint32_t>(panels->second.view->surfaces().size());
    return Value(core::json::Object{{"texts", count(texts)}, {"panels", count(visible)}, {"panel_bytes", Value(static_cast<std::int64_t>(source ? source->bytes() : 0))},
                                    {"label_bytes", Value(static_cast<std::uint64_t>(layer ? layer->storage_bytes() : 0))}, {"labels", count(s.labels)}, {"candidates", count(s.candidates)}, {"shown", count(s.shown)},
                                    {"blocked", count(s.blocked)}, {"occluded", count(s.occluded)}, {"rays", count(s.rays)}, {"moved", count(s.moved)}});
}

ui::LabelOptions ui_label_settings() {
    const std::lock_guard lock(detail::services_mutex());
    return detail::state().label_options;
}

std::shared_ptr<UiCanvases> make_ui_canvases(rhi::Device& device, rhi::Format screen) {
    auto made = std::make_shared<UiCanvases>();
    made->device = &device;
    made->screen = screen;
    made->canvas = std::make_unique<ui::CanvasRenderer>(device, screen);
    made->hdr = std::make_unique<ui::CanvasRenderer>(device, rhi::Format::RGBA16Float);
    return made;
}

void ui_take_canvases(std::shared_ptr<UiCanvases> made) {
    if (made) detail::state().made_canvases = std::move(made);
}

bool ui_bind_component(std::uint64_t document, std::string_view path, ecs::World& world, ecs::Entity entity,
                       ecs::TypeId component, std::string_view field, bool writable) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_bind_component(document, path, world, entity, component, field, writable);
}

bool ui_unbind_component(std::uint64_t document, std::string_view path) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::ui_unbind_component(document, path);
}

namespace { std::atomic<bool> g_hold_texts{false}; }
void hold_project_text_reads(bool on) noexcept { g_hold_texts.store(on, std::memory_order_release); }

void read_project_texts(ProjectTexts& t) {
    JAGE_PROFILE_ZONE("ui.texts_read", "script-ui");
    while (g_hold_texts.load(std::memory_order_acquire)) platform::sleep_ns(1'000'000);
    jobs::Counter fonts;
    for (ProjectTexts::Font& f : t.fonts) {
        jobs::JobDesc d;
        d.name = "project-font-read";
        d.subsystem = "ui";
        d.background = true;
        d.signal = &fonts;
        d.fn = [&f, sets = t.sets.get(), size = t.font_size] { detail::read_font(f, *sets, size); };
        jobs::run(std::move(d));
    }
    if (t.shader_manifest && t.root) {
        t.shaders = build::read_project_shaders(*t.shader_manifest, *t.root);
        t.shader_manifest.reset();
    }
    t.terms = detail::read_loc_sources(t.folder, t.root.get());
    if (jobs::started()) jobs::wait(fonts);
    t.read.store(true, std::memory_order_seq_cst);
    t.read.notify_all();
}

void take_project_texts(const std::shared_ptr<ProjectTexts>& texts) {
    const std::lock_guard lock(detail::services_mutex());
    if (detail::State& s = detail::state(); texts != nullptr && s.texts == texts && s.texts_awaited) detail::take_texts();
}

void load_ui_fonts() {
    const std::lock_guard lock(detail::services_mutex());
    (void)detail::fonts();
}

void retry_ui_fonts() {
    const std::lock_guard lock(detail::services_mutex());
    if (detail::State& s = detail::state(); s.fonts) (void)s.fonts->retry_unread_faces();
}

void set_ui_glyph_clock(bool wall) {
    const std::lock_guard lock(detail::services_mutex());
    detail::fonts()->set_clock(wall ? ui::GlyphClock::Wall : ui::GlyphClock::Fixed);
}

bool ui_glyph_clock_wall() {
    const std::lock_guard lock(detail::services_mutex());
    const detail::State& s = detail::state();
    return s.fonts && s.fonts->clock() == ui::GlyphClock::Wall;
}

std::vector<assets::GlyphUse> ui_drawn_glyphs(bool on_demand_only) {
    const std::lock_guard lock(detail::services_mutex());
    detail::State& s = detail::state();
    return s.fonts ? s.fonts->drawn(on_demand_only) : std::vector<assets::GlyphUse>{};
}

void prefetch_ui_glyphs(std::span<const assets::GlyphUse> uses) {
    const std::lock_guard lock(detail::services_mutex());
    detail::fonts()->prefetch(uses);
}

UiTextAtLoad prepare_ui_text_at_load() {
    const std::lock_guard lock(detail::services_mutex());
    detail::State& s = detail::state();
    UiTextAtLoad out;
    if (!s.fonts) return out;
    const std::int64_t start = platform::monotonic_ns();
    const ui::GlyphStats before = s.fonts->stats();
    {
        const ui::LoadScope scope;
        for (const std::uint64_t id : s.order) {
            detail::Doc* d = detail::doc(id);
            if (!detail::screen(d)) continue;
            detail::layout_size(*d);  // the size frame 1 lays the document out at
            const std::unique_ptr<ui::Document> copy = d->doc->copy_for_load();
            ui::Painter painter(detail::fonts());  // its own caches and no image provider: no image is resolved or decoded here
            painter.set_pixel_grid(copy->pixel_grid());
            copy->set_measure(painter.measure());
            copy->set_caret_locator(painter.caret_locator());
            (void)copy->update(0);
            s.fonts->settle();
            ui::DrawList list;
            painter.paint(*copy, list);
            s.fonts->settle();
            ++out.documents;
        }
    }
    const ui::GlyphStats after = s.fonts->stats();
    out.faces = after.faces_read_at_load - before.faces_read_at_load;
    out.glyphs = after.rasterised_at_load - before.rasterised_at_load;
    out.ns = platform::monotonic_ns() - start;
    return out;
}

void load_ui_glyph_pages() {
    const std::lock_guard lock(detail::services_mutex());
    detail::State& s = detail::state();
    if (detail::host().device == nullptr || !s.fonts) return;
    detail::gate();  // the pages are created on the device
    if (!s.textures || &s.textures->device() != detail::host().device) { s.textures = std::make_shared<ui::DeviceTextures>(*detail::host().device); s.textures->set_copy_limits(s.copy_limits); }
    s.textures->take_glyphs_at_load(*s.fonts);
}

UiGlyphPages ui_glyph_pages() {
    const std::lock_guard lock(detail::services_mutex());
    const detail::State& s = detail::state();
    if (!s.textures) return {};
    const ui::DeviceTextures::GlyphUploads& u = s.textures->glyph_uploads();
    return UiGlyphPages{u.pages_with_data, u.unseen_pages, u.bands};
}

std::uint64_t ui_font_sets_made() noexcept { return detail::font_sets_made().load(std::memory_order_relaxed); }

ui::GlyphStats ui_glyph_stats() {
    const std::lock_guard lock(detail::services_mutex());
    detail::State& s = detail::state();
    return s.fonts ? s.fonts->stats() : ui::GlyphStats{};
}

std::vector<UiGlyphFaceBytes> ui_glyph_face_bytes() {
    const std::lock_guard lock(detail::services_mutex());
    const detail::State& s = detail::state();
    std::vector<UiGlyphFaceBytes> out;
    if (!s.fonts) return out;
    std::map<std::string, std::uint64_t> by_family;
    for (std::size_t i = 0; i < s.fonts->count(); ++i) {
        const std::size_t bytes = s.fonts->face(i).page_bytes();
        if (bytes != 0) by_family[s.fonts->face(i).family] += static_cast<std::uint64_t>(bytes);
    }
    out.reserve(by_family.size());
    for (const auto& [family, bytes] : by_family) out.push_back(UiGlyphFaceBytes{family, bytes});
    return out;
}

std::size_t ui_glyphs_pending() {
    const std::lock_guard lock(detail::services_mutex());
    detail::State& s = detail::state();
    return s.fonts ? s.fonts->waiting() : 0;
}

std::string ui_glyphs_pending_names() {
    const std::lock_guard lock(detail::services_mutex());
    detail::State& s = detail::state();
    return s.fonts ? s.fonts->pending_names() : std::string();
}

bool ui_all_text_drawn(std::uint64_t document) {
    const std::lock_guard lock(detail::services_mutex());
    return detail::doc_all_text_drawn(document) != 0;
}

UiTexts ui_texts() {
    const std::lock_guard lock(detail::services_mutex());
    const detail::State& s = detail::state();
    return UiTexts{s.texts_painted, s.texts_waiting, s.text_glyphs};
}

void set_ui_picture_frame(bool on) {
    const std::lock_guard lock(detail::services_mutex());
    detail::ui_set_picture_frame(on);
}

namespace {
const ui::Element* pick_visual_element(const ui::Element& el, float x, float y, bool is_root, bool sorted = false) {
    const ui::ComputedStyle& s = el.style();
    if (s.display == ui::Display::None || s.visibility == ui::Visibility::Hidden) return nullptr;
    if (s.rotate != 0.0f || s.scale_x != 1.0f || s.scale_y != 1.0f) {
        if (s.scale_x == 0.0f || s.scale_y == 0.0f) return nullptr;
        const ui::Rect& w = el.box().world;
        const float cx = w.x + s.transform_origin_x.resolve(w.width);
        const float cy = w.y + s.transform_origin_y.resolve(w.height);
        const float a = -s.rotate * 0.017453292f;
        const float dx = x - cx, dy = y - cy;
        x = cx + (dx * std::cos(a) - dy * std::sin(a)) / s.scale_x;
        y = cy + (dx * std::sin(a) + dy * std::cos(a)) / s.scale_y;
    }
    const bool inside = el.box().world.contains(x, y);
    if (!inside && s.overflow != ui::Overflow::Visible) return nullptr;
    if ((sorted && !ui::creates_stacking_context(el)) || !ui::needs_stacking_sort(el)) {
        for (std::size_t i = el.children().size(); i-- > 0;)
            if (const ui::Element* hit = pick_visual_element(*el.children()[i], x, y, false, true)) return hit;
    } else {
        std::vector<ui::StackingEntry> entries;
        ui::collect_stacking_context(el, entries);
        for (std::size_t i = entries.size(); i-- > 0;) {
            const ui::StackingEntry& entry = entries[i];
            const ui::Element& target = *entry.element;
            if (entry.is_stacking_context) {
                if (const ui::Element* hit = pick_visual_element(target, x, y, false)) return hit;
            } else if (target.style().visibility == ui::Visibility::Visible && target.box().world.contains(x, y) &&
                       (target.picking() || target.type() == "Label" || target.type() == "InputGlyph" || !target.text().empty() || !target.attribute("loc").empty())) {
                return &target;
            }
        }
    }
    if (is_root || !inside) return nullptr;
    if (el.picking() || el.type() == "Label" || el.type() == "InputGlyph" || !el.text().empty() || !el.attribute("loc").empty())
        return &el;
    return nullptr;
}
}  // namespace

bool pick_screen_ui(float px, float py, UiPickInfo& out) {
    out = {};
    const auto lock = lock_services();
    detail::State& s = detail::state();
    for (auto it = s.order.rbegin(); it != s.order.rend(); ++it) {
        detail::Doc* candidate = detail::doc(*it);
        if (!detail::screen(candidate)) continue;
        const ui::ComputedStyle& rs = candidate->doc->root().style();
        if (rs.display == ui::Display::None || rs.visibility == ui::Visibility::Hidden) continue;
        float tw = 0, th = 0;
        detail::target_size(*candidate, tw, th);
        const float dw = candidate->doc->width();
        const float dh = candidate->doc->height();
        if (tw <= 0.0f || th <= 0.0f || dw <= 0.0f || dh <= 0.0f) continue;
        const float lx = px * (dw / tw);
        const float ly = py * (dh / th);
        const ui::Element* hit = pick_visual_element(candidate->doc->root(), lx, ly, true);
        if (hit == nullptr) continue;
        std::vector<const ui::Element*> chain;
        for (const ui::Element* cur = hit; cur != nullptr; cur = cur->parent()) chain.push_back(cur);
        std::reverse(chain.begin(), chain.end());
        std::string selector;
        for (std::size_t i = 0; i < chain.size(); ++i) {
            if (i != 0) selector += " > ";
            selector.append(chain[i]->type());
            if (!chain[i]->name().empty()) { selector += "#"; selector += chain[i]->name(); }
            for (const std::string& cls : chain[i]->classes()) { selector += "."; selector += cls; }
        }
        out.document_id = candidate->id;
        out.document = !candidate->doc->name().empty() ? std::string(candidate->doc->name())
                       : !candidate->name.empty() ? candidate->name
                       : ("doc#" + std::to_string(candidate->id));
        out.sorting_order = static_cast<float>(candidate->doc->sorting_order());
        out.element_id = hit->id();
        out.element_name = hit->name();
        out.element_type = std::string(hit->type());
        out.selector = std::move(selector);
        out.classes = hit->classes();
        ui::collect_used_tokens(*candidate->doc, *hit, out.tokens);
        out.loc_term = hit->attribute("loc");
        if (hit->password_protected()) {
            out.text = hit->password() ? hit->mask_run().display : std::string{};
        } else {
            out.text = hit->display_text();
        }
        const float sx = tw / dw;
        const float sy = th / dh;
        const ui::Rect& w = hit->box().world;
        out.bounds_px = {w.x * sx, w.y * sy, w.width * sx, w.height * sy};
        return true;
    }
    return false;
}

void hold_ui_glyph_jobs(bool on) noexcept { ui::hold_glyph_jobs(on); }
void delay_ui_face_reads(std::uint32_t ms) noexcept { ui::delay_face_reads(ms); }

namespace {
void ui_shader_census(renderer::Renderer& renderer) { ui::CanvasRenderer::census_pipelines(renderer.device()); }
void ui_view_shaders(renderer::Renderer& renderer) {
    for (shaders::CompileRequest& req : ui::canvas_requests(rhi::shader_target(renderer.device()))) renderer.queue_census_shader(std::move(req));
}
[[maybe_unused]] const bool g_ui_census = (renderer::register_shader_census(&ui_shader_census), renderer::register_view_shaders(&ui_view_shaders), true);
}  // namespace

}  // namespace jage::scripting::bindings
