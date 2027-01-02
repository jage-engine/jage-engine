#include "animation_preview.hpp"
#include "road_window.hpp"
#include "jage/core/profile_stream.hpp"
#include "jage/core/memory.hpp"
#include <map>
#include "sequence_preview.hpp"
#include "jage/scripting/bindings.hpp"
#include "jage/editor/entity_menu.hpp"
#include "jage/editor/scene_gizmos.hpp"
#include "jage/editor/app.hpp"
#include "view_sources.hpp"
#include "editor_code.hpp"

#include "profile_memory.hpp"
#include "vfx_graph_preview.hpp"
#include "engine_parts.hpp"
#include <algorithm>
#include <utility>
#include <cmath>
#include <cstdio>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <mutex>

#include "jage/assets/image.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/profiler.hpp"
#include "jage/core/saturate.hpp"
#include "jage/core/version.hpp"
#include "jage/core/work.hpp"
#include "jage/editor/asset_files.hpp"
#include "jage/editor/extensions.hpp"
#include "jage/editor/file_questions.hpp"
#include "jage/editor/audio_environment.hpp"
#include "jage/editor/game_view.hpp"
#include "jage/editor/edit_systems.hpp"
#include "jage/editor/icons.hpp"
#include "jage/editor/launch.hpp"
#include "jage/editor/menus.hpp"
#include "jage/editor/screenshot.hpp"
#include "jage/editor/preferences.hpp"
#include "jage/editor/tour.hpp"
#include "jage/editor/viewport.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/app_menu.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/desktop.hpp"
#include "jage/platform/dialog.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/profile_recording.hpp"
#include "jage/platform/termination.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/player/annotate.hpp"
#include "jage/player/player.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/scene/project.hpp"
#include "jage/ui/credits.hpp"
#include "object_brush.hpp"
#include "scene_2d_overlay.hpp"
#include "scene_tool.hpp"
#include "view_tools.hpp"
#include "spline_tool.hpp"
#include "start_window.hpp"
#include "terrain_tool.hpp"
#include "tile_palette.hpp"

namespace jage::editor {
namespace {
using core::json::Value;

std::string find_up(const char* rel) {
    const std::string exe = platform::executable_directory();
    for (const char* up : {"..", "../..", "../../..", "../../../..", "../../../../..", "../share/jage"}) { const std::string n = platform::normalize(platform::join(platform::join(exe, up), rel)); if (platform::exists(n)) return n; }
    return {};
}
}  // namespace

bool render_splash_preview(Session& session, std::string_view source, std::uint64_t& key, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba);  // splash_panel.cpp
bool render_vfx_preview(Session& session, std::string_view source, std::uint64_t& key, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba);  // vfx_panel.cpp

struct EditorImageProvider::PreviewPicture { std::uint64_t key = 0, fingerprint = 0; std::uint32_t width = 0, height = 0; std::vector<std::uint8_t> rgba; };  // no pixels: it could not be made
struct EditorImageProvider::PreviewAsync {
    using Ready = PreviewPicture;
    mutable std::mutex mutex;
    std::condition_variable cv;
    std::vector<Ready> ready;
    std::atomic<int> in_flight{0};
    void put(Ready picture) {
        {
            const std::lock_guard lock(mutex);
            ready.push_back(std::move(picture));
        }
        in_flight.fetch_sub(1, std::memory_order_acq_rel);
        cv.notify_all();
        platform::wake_events();
    }
};

namespace {
// The picture in the file, small enough for a row; no pixels when it is none.
void read_annotation_picture(const std::string& path, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
    constexpr std::uint32_t kAnnotationThumb = 160;
    std::vector<std::uint8_t> bytes;
    assets::Image img;
    std::string error;
    if (!platform::read_file(path, bytes) || !assets::decode_image_rgba8(bytes, img, error) || img.width == 0 || img.height == 0) return;
    const float scale = std::min({1.0f, static_cast<float>(kAnnotationThumb) / static_cast<float>(img.width), static_cast<float>(kAnnotationThumb) / static_cast<float>(img.height)});
    width = std::max(1u, core::saturate_cast<std::uint32_t>(static_cast<float>(img.width) * scale));
    height = std::max(1u, core::saturate_cast<std::uint32_t>(static_cast<float>(img.height) * scale));
    rgba.resize(static_cast<std::size_t>(width) * height * 4);
    for (std::uint32_t y = 0; y < height; ++y) for (std::uint32_t x = 0; x < width; ++x) {
        const std::uint32_t x0 = x * img.width / width, x1 = std::max(x0 + 1, (x + 1) * img.width / width);
        const std::uint32_t y0 = y * img.height / height, y1 = std::max(y0 + 1, (y + 1) * img.height / height);
        std::uint32_t acc[4] = {0, 0, 0, 0}, n = 0;
        for (std::uint32_t sy = y0; sy < y1; ++sy) for (std::uint32_t sx = x0; sx < x1; ++sx) {
            const std::uint8_t* px = &img.pixels[(static_cast<std::size_t>(sy) * img.width + sx) * 4];
            for (int c = 0; c < 4; ++c) acc[c] += px[c];
            ++n;
        }
        std::uint8_t* dst = &rgba[(static_cast<std::size_t>(y) * width + x) * 4];
        for (int c = 0; c < 4; ++c) dst[c] = static_cast<std::uint8_t>(acc[c] / std::max(1u, n));
    }
}

struct DecodedSheetCache {
    struct Entry {
        std::string path;
        std::uint64_t size = 0;
        std::int64_t modified_ns = 0;
        std::shared_ptr<const assets::Image> img;
    };
    std::mutex mutex;
    std::vector<Entry> entries;
    std::atomic<std::uint64_t> decodes{0};
};

DecodedSheetCache& sheet_cache() {
    static DecodedSheetCache c;
    return c;
}

std::shared_ptr<const assets::Image> decode_sheet_cached(const std::string& path, std::uint64_t size, std::int64_t modified_ns) {
    DecodedSheetCache& cache = sheet_cache();
    {
        const std::lock_guard lock(cache.mutex);
        for (std::size_t i = 0; i < cache.entries.size(); ++i) {
            if (cache.entries[i].path == path && cache.entries[i].size == size && cache.entries[i].modified_ns == modified_ns) {
                auto img = cache.entries[i].img;
                if (i + 1 < cache.entries.size()) {
                    auto moved = std::move(cache.entries[i]);
                    cache.entries.erase(cache.entries.begin() + static_cast<std::ptrdiff_t>(i));
                    cache.entries.push_back(std::move(moved));
                }
                return img;
            }
        }
    }
    std::vector<std::uint8_t> bytes;
    auto img = std::make_shared<assets::Image>();
    std::string error;
    if (!platform::read_file(path, bytes) || !assets::decode_image_rgba8(bytes, *img, error) || img->width == 0 || img->height == 0) return nullptr;
    cache.decodes.fetch_add(1, std::memory_order_relaxed);
    const std::lock_guard lock(cache.mutex);
    for (const auto& e : cache.entries) {
        if (e.path == path && e.size == size && e.modified_ns == modified_ns) return e.img;
    }
    if (cache.entries.size() >= 8) cache.entries.erase(cache.entries.begin());
    cache.entries.push_back({path, size, modified_ns, img});
    return img;
}

void read_sprite_thumbnail(const std::string& path, std::uint64_t size, std::int64_t modified_ns, const assets::SpriteRect& rect, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
    constexpr std::uint32_t kThumb = 48;
    const auto img_ptr = decode_sheet_cached(path, size, modified_ns);
    if (!img_ptr) return;
    const assets::Image& img = *img_ptr;
    const std::uint32_t rx = std::min(rect.x, img.width - 1);
    const std::uint32_t rw = rect.width > 0 ? std::min(rect.width, img.width - rx) : (img.width - rx);
    const std::uint32_t rh = rect.height > 0 ? std::min(rect.height, img.height) : img.height;
    const std::uint32_t top_y = rect.y + rh <= img.height ? (img.height - rect.y - rh) : 0;
    const std::uint32_t ch = std::min(rh, img.height - top_y);
    if (rw == 0 || ch == 0) return;
    const float scale = std::min(static_cast<float>(kThumb) / static_cast<float>(rw), static_cast<float>(kThumb) / static_cast<float>(ch));
    width = std::max(1u, core::saturate_cast<std::uint32_t>(std::round(static_cast<float>(rw) * scale)));
    height = std::max(1u, core::saturate_cast<std::uint32_t>(std::round(static_cast<float>(ch) * scale)));
    rgba.resize(static_cast<std::size_t>(width) * height * 4);
    for (std::uint32_t y = 0; y < height; ++y) {
        const std::uint32_t sy = top_y + std::min(ch - 1, (y * ch) / height);
        for (std::uint32_t x = 0; x < width; ++x) {
            const std::uint32_t sx = rx + std::min(rw - 1, (x * rw) / width);
            const std::uint8_t* src = &img.pixels[(static_cast<std::size_t>(sy) * img.width + sx) * 4];
            std::uint8_t* dst = &rgba[(static_cast<std::size_t>(y) * width + x) * 4];
            for (int c = 0; c < 4; ++c) dst[c] = src[c];
        }
    }
}
}  // namespace

EditorImageProvider::EditorImageProvider(Session& session, bool wait) : session_(session), thumbs_(session, wait), views_(std::make_unique<ViewImages>(session)), preview_async_(std::make_shared<PreviewAsync>()) {}

std::uint64_t sprite_sheet_decode_count() noexcept { return sheet_cache().decodes.load(std::memory_order_relaxed); }

EditorImageProvider::~EditorImageProvider() { wait_material_previews(); }

bool EditorImageProvider::has_ready_material_previews() const {
    if (!preview_async_) return false;
    const std::lock_guard lock(preview_async_->mutex);
    return !preview_async_->ready.empty();
}

bool EditorImageProvider::pump_material_previews() {
    if (!preview_async_) return false;
    std::vector<PreviewAsync::Ready> done;
    {
        const std::lock_guard lock(preview_async_->mutex);
        done.swap(preview_async_->ready);
    }
    bool updated = false;
    for (PreviewAsync::Ready& item : done) {
        auto it = material_refs_.find(item.key);
        const bool annotation = it == material_refs_.end();
        if (annotation && (it = annotation_refs_.find(item.key)) == annotation_refs_.end()) continue;
        if (!annotation && item.rgba.empty()) { if (it->second.in_flight_fp == item.fingerprint) it->second.in_flight_fp = 0; continue; }
        updated = take_preview(it->second, std::move(item)) || updated;
    }
    return updated;
}

bool EditorImageProvider::take_preview(MaterialSlot& slot, PreviewPicture item) {
    if (slot.in_flight_fp == item.fingerprint) slot.in_flight_fp = 0;
    slot.shown_fp = item.fingerprint;
    slot.ref = item.rgba.empty() ? ui::TextureRef{} : ui::TextureRef{item.key, item.width, item.height};
    if (!item.rgba.empty()) pending_.push_back(Pending{item.key, item.width, item.height, std::move(item.rgba), true, false});
    return true;
}

void EditorImageProvider::draw_beside(MaterialSlot& slot, PreviewPicture picture, std::string_view name, std::function<void(PreviewPicture&)> draw) {
    if (slot.shown_fp == picture.fingerprint || slot.in_flight_fp == picture.fingerprint) return;
    slot.in_flight_fp = picture.fingerprint;
    if (sync_material_previews_ || !session_.saves_beside() || !jobs::started()) {  // a picture that is taken now has it
        draw(picture);
        take_preview(slot, std::move(picture));
        return;
    }
    preview_async_->in_flight.fetch_add(1, std::memory_order_acq_rel);
    jobs::JobDesc job;
    job.name = name;
    job.subsystem = "editor";
    job.top_level = true;
    job.background = true;
    job.fn = [async = preview_async_, draw = std::move(draw), picture = std::move(picture)]() mutable {
        draw(picture);
        async->put(std::move(picture));
    };
    jobs::run(std::move(job));
}

void EditorImageProvider::wait_material_previews() {
    if (!preview_async_) return;
    std::unique_lock lock(preview_async_->mutex);
    preview_async_->cv.wait(lock, [&] { return preview_async_->in_flight.load(std::memory_order_acquire) == 0; });
    lock.unlock();
    (void)pump_material_previews();
}

void EditorImageProvider::retain_material_previews(const std::set<std::uint64_t>& active, ui::DeviceTextures* textures) {
    for (auto it = material_refs_.begin(); it != material_refs_.end();) {
        if (active.contains(it->first)) { ++it; continue; }
        const std::uint64_t key = it->first;
        it = material_refs_.erase(it);
        if (textures != nullptr) textures->forget(key);
        else pending_.push_back(Pending{key, 0, 0, {}, false, true});
    }
}

bool EditorImageProvider::resolve(std::string_view source, ui::TextureRef& out, ui::ImagePixels* pixels) {
    (void)pixels;
    if (source.starts_with("splash:")) {
        // the Game panel's splash preview: one texture whose pixels change with the time and the settings
        if (source != last_splash_ || session_.version() != splash_version_) {
            Pending pend{0, 0, 0, {}, true};
            splash_ref_ = ui::TextureRef{};
            if (render_splash_preview(session_, source, pend.key, pend.width, pend.height, pend.rgba)) { splash_ref_ = ui::TextureRef{pend.key, pend.width, pend.height}; pending_.push_back(std::move(pend)); }
            last_splash_ = std::string(source);
            splash_version_ = session_.version();
        }
        out = splash_ref_;
        return out.key != 0;
    }
    if (source.starts_with("vfx:")) {
        // the Particle System panel's preview: one texture whose pixels follow the time and the emitter's components
        if (source != last_vfx_ || session_.version() != vfx_version_) {
            Pending pend{0, 0, 0, {}, true};
            vfx_ref_ = ui::TextureRef{};
            if (render_vfx_preview(session_, source, pend.key, pend.width, pend.height, pend.rgba)) { vfx_ref_ = ui::TextureRef{pend.key, pend.width, pend.height}; pending_.push_back(std::move(pend)); }
            last_vfx_ = std::string(source);
            vfx_version_ = session_.version();
        }
        out = vfx_ref_;
        return out.key != 0;
    }
    if (source.starts_with("material:")) {
        (void)pump_material_previews();
        std::uint64_t key = 0, fp = 0;
        std::uint32_t w = 0, h = 0;
        if (!material_preview_fingerprint(session_, source, key, fp, w, h)) return false;
        MaterialSlot& slot = material_refs_[key];
        if (slot.shown_fp == fp && slot.ref.key != 0) {
            out = slot.ref;
            return true;
        }
        if (sync_material_previews_ || !jobs::started()) {
            MaterialPreviewSnapshot snap;
            std::string error;
            std::vector<std::uint8_t> rgba;
            if (prepare_material_preview_snapshot(session_, source, snap, error) && render_material_preview_snapshot(snap, rgba, error)) {
                slot.shown_fp = fp;
                slot.in_flight_fp = 0;
                slot.ref = ui::TextureRef{key, snap.width, snap.height};
                pending_.push_back(Pending{key, snap.width, snap.height, std::move(rgba), true, false});
            }
        } else if (slot.in_flight_fp != fp) {
            MaterialPreviewSnapshot snap;
            std::string error;
            if (prepare_material_preview_snapshot(session_, source, snap, error)) {
                slot.in_flight_fp = fp;
                std::shared_ptr<PreviewAsync> async = preview_async_;
                async->in_flight.fetch_add(1, std::memory_order_acq_rel);
                jobs::JobDesc job;
                job.name = "material-preview";
                job.subsystem = "editor";
                job.top_level = true;
                job.background = true;
                job.fn = [async, snap = std::move(snap)]() mutable {
                    std::vector<std::uint8_t> rgba;
                    std::string err;
                    if (!render_material_preview_snapshot(snap, rgba, err)) rgba.clear();
                    async->put(PreviewAsync::Ready{snap.key, snap.fingerprint, snap.width, snap.height, std::move(rgba)});
                };
                jobs::run(std::move(job));
            }
        }
        out = slot.ref;
        return out.key != 0;
    }
    if (source == kStartPictureSource) {
        PreviewPicture picture;
        picture.key = picture.fingerprint = core::fnv1a64(source) | 1u;
        picture.width = kAboutPixels;
        picture.height = kAboutPixels * kStartPictureHeight / kStartPictureWidth;
        MaterialSlot& slot = annotation_refs_[picture.key];
        draw_beside(slot, std::move(picture), "about-picture", [](PreviewPicture& p) {
            if (!StartPicture(editor_start_picture(), std::string(core::version_name())).paint(p.width, p.height, static_cast<float>(p.width) / static_cast<float>(kStartPictureWidth), p.rgba)) p.rgba.clear();
        });
        out = slot.ref;
        return out.key != 0;
    }
    if (source.starts_with("annotation:") || source.starts_with("annotation-packaged:")) {
        if (!session_.has_project()) return false;
        const bool packaged = source.starts_with("annotation-packaged:");
        const std::string_view rel = packaged ? source.substr(20) : source.substr(11);
        if (rel.empty() || !player::annotate::stays_below_relative(rel)) return false;
        const std::string root = packaged ? player::annotate::packaged_root_for_project(session_.project_folder())
                                          : player::annotate::project_root(session_.project_folder());
        if (root.empty()) return false;
        const std::string full = platform::normalize(platform::join(root, rel));
        platform::FileInfo file;
        if (!platform::stat(full, file) || file.directory) return false;
        PreviewAsync::Ready picture;
        picture.key = core::fnv1a64(source) | 1u;
        picture.fingerprint = core::fnv1a64(std::to_string(file.size) + " " + std::to_string(file.modified_ns)) | 1u;
        MaterialSlot& slot = annotation_refs_[picture.key];
        draw_beside(slot, std::move(picture), "annotation-picture", [full](PreviewPicture& p) { read_annotation_picture(full, p.width, p.height, p.rgba); });
        out = slot.ref;
        return out.key != 0;
    }
    if (const std::size_t colon = source.find(':'); colon != std::string_view::npos && colon > 0) {
        if (const ViewSource* view = view_source_registry.find(source.substr(0, colon)); view && views_->resolve(*view, source, out)) return true;
        if (const ImageSource* registered = image_source_registry.find(source.substr(0, colon)); registered != nullptr && registered->render != nullptr) {
            auto it = registered_.find(source);
            if (it == registered_.end()) it = registered_.emplace(std::string(source), SourceSlot{}).first;
            SourceSlot& slot = it->second;
            const std::uint64_t revision = registered->revision != nullptr ? registered->revision(session_, source, sync_material_previews_) : 0;
            if (revision != slot.revision) {
                Pending pend{core::fnv1a64(source) | 1u, 0, 0, {}, true};
                if (registered->render(session_, source, pend.width, pend.height, pend.rgba) && pend.width > 0 && pend.height > 0 &&
                    pend.rgba.size() == std::size_t{pend.width} * pend.height * 4) {
                    slot.ref = ui::TextureRef{pend.key, pend.width, pend.height};
                    pending_.push_back(std::move(pend));
                }
                slot.revision = revision;
            }
            out = slot.ref;
            return out.key != 0;
        }
    }
    if (source.starts_with(ui::kEngineLogo)) {
        const auto [it, made] = cache_.try_emplace(std::string(source));
        std::span<const std::uint8_t> png;
        assets::Image img;
        std::string error;
        if (Pending pend{core::fnv1a64(source) | 1u, 0, 0, {}, true}; made && ui::engine_logo_png(source, png, pend.width, pend.height) && assets::decode_image_rgba8(png, img, error)) {
            it->second = ui::TextureRef{pend.key, pend.width, pend.height};
            pend.rgba = std::move(img.pixels);
            pending_.push_back(std::move(pend));
        }
        out = it->second;
        return out.key != 0;
    }
    if (source.starts_with("sprite:")) {
        if (session_.assets() == nullptr) return false;
        const assets::AssetId sid = assets::AssetId::parse(source.substr(7));
        if (!sid.valid()) return false;
        assets::SpriteInfo info;
        std::string full;
        {
            const auto lock = session_.asset_lock();
            if (!assets::read_sprite(*session_.assets(), sid, info)) return false;
            const auto rec = session_.assets()->find(info.texture);
            if (!rec) return false;
            if (std::string refused; !assets_path(session_, "sprite", rec->path, full, refused)) return false;
        }
        platform::FileInfo file;
        if (!platform::stat(full, file) || file.directory) return false;
        PreviewAsync::Ready picture;
        picture.key = core::fnv1a64(source) | 1u;
        const std::string fp_key = std::to_string(file.size) + " " + std::to_string(file.modified_ns) + " " +
                                   std::to_string(info.def.rect.x) + " " + std::to_string(info.def.rect.y) + " " +
                                   std::to_string(info.def.rect.width) + " " + std::to_string(info.def.rect.height);
        picture.fingerprint = core::fnv1a64(fp_key) | 1u;
        auto [it, inserted] = annotation_refs_.try_emplace(picture.key);
        if (inserted) {
            annotation_order_.push_back(picture.key);
            constexpr std::size_t kMaxAnnotationRefs = 2048;
            while (annotation_order_.size() > kMaxAnnotationRefs) {
                const std::uint64_t old_key = annotation_order_.front();
                annotation_order_.erase(annotation_order_.begin());
                if (old_key == picture.key) continue;
                if (const auto oit = annotation_refs_.find(old_key); oit != annotation_refs_.end()) {
                    if (oit->second.ref.key != 0) pending_.push_back(Pending{old_key, 0, 0, {}, false, true});
                    annotation_refs_.erase(oit);
                }
            }
        }
        MaterialSlot& slot = it->second;
        const assets::SpriteRect rect = info.def.rect;
        const std::uint64_t fsize = file.size;
        const std::int64_t fmtime = file.modified_ns;
        draw_beside(slot, std::move(picture), "sprite-thumb", [full, fsize, fmtime, rect](PreviewPicture& p) { read_sprite_thumbnail(full, fsize, fmtime, rect, p.width, p.height, p.rgba); });
        out = slot.ref;
        return out.key != 0;
    }
    if (source.starts_with("sheet:")) return thumbs_.resolve(source.substr(6), 1024, out, true);
    if (source.starts_with("asset:")) return thumbs_.resolve(source.substr(6), kThumb, out);
    if (source.starts_with("thumb:")) {
        const std::size_t colon = source.find(':', 6);
        std::uint32_t size = 0;
        for (const char c : source.substr(6, colon == std::string_view::npos ? 0 : colon - 6)) size = c >= '0' && c <= '9' ? size * 10 + static_cast<std::uint32_t>(c - '0') : 0;
        return size > 0 && size <= 1024 && thumbs_.resolve(source.substr(colon + 1), size, out);
    }
    return false;
}

bool EditorImageProvider::registered_sources_moved() {
    for (const auto& [source, slot] : registered_) {
        const ImageSource* registered = image_source_registry.find(std::string_view(source).substr(0, source.find(':')));
        if (registered != nullptr && registered->revision != nullptr && registered->revision(session_, source, false) != slot.revision) return true;
    }
    return false;
}

void EditorImageProvider::retain_registered_sources(const std::set<std::string, std::less<>>& active, ui::DeviceTextures* textures) {
    for (auto it = registered_.begin(); it != registered_.end();) {
        if (active.contains(it->first)) { ++it; continue; }
        if (it->second.ref.key != 0) {
            if (textures != nullptr) textures->forget(it->second.ref.key);
            else pending_.push_back(Pending{it->second.ref.key, 0, 0, {}, false, true});
        }
        it = registered_.erase(it);
    }
}

std::vector<EditorImageProvider::Pending> EditorImageProvider::take_pending() {
    std::vector<Pending> out;
    out.swap(pending_);
    for (AssetThumbs::Picture& p : thumbs_.take_pictures()) out.push_back(Pending{p.key, p.width, p.height, std::move(p.rgba), true});
    return out;
}

std::string editor_theme_path() { return find_up("engine/editor/theme/editor.uss"); }
namespace {
ui::WindowHostDesc editor_host_desc(bool headless) {
    ui::WindowHostDesc d;
    d.subsystem = "editor";
    d.device_name = "jage-editor";
    d.title = std::string(core::kProductName);
    const std::string theme = editor_theme_path();
    if (!theme.empty()) d.stylesheets.push_back(theme);
    d.installed_font_fallback = true;
    d.headless = headless;
    d.fits_work_area = true;
    d.file_drops = true;
    return d;
}
}  // namespace

// Before the first frame of a scene, and without one, the panel shows its own background.
static void show_scene_picture(ui::CanvasRenderer& r, rhi::TextureHandle picture) {
    if (picture.valid()) r.set_external_image(kViewportImageKey, picture);
    else r.await_external_image(kViewportImageKey);
}

static void show_camera_preview(ui::CanvasRenderer& r, Session& s) {
    if (!camera_preview_active(s)) return;
    if (const rhi::TextureHandle preview = scene_view(s).camera_preview(); preview.valid()) r.set_external_image(kCameraPreviewImageKey, preview);
    else r.await_external_image(kCameraPreviewImageKey);
}

// The Scene view's annotation is open and in sight.
bool EditorApp::annotating() {
    if (!viewport_annotate_state(session_).active) return false;
    return std::ranges::any_of(host_.windows(), [](const auto& w) { return w->doc != nullptr && w->doc->root().find("viewport-annotate-bar") != nullptr; });
}

// The annotation's picture, uploaded when it changed; `whole` for a renderer of its own.
void EditorApp::show_annotated_picture(ui::CanvasRenderer& r, bool whole) {
    const ViewportAnnotateState& st = viewport_annotate_state(session_);
    const player::annotate::Draft& d = st.desk.draft;
    const std::shared_ptr<const std::vector<std::uint8_t>> picture = st.active ? d.picture : nullptr;
    if (!whole) {
        if (picture == annotated_picture_) return;
        annotated_picture_ = picture;
        if (picture == nullptr) r.textures().forget(kAnnotateImageKey);
    }
    if (picture != nullptr) r.update_image(kAnnotateImageKey, d.info.image.width, d.info.image.height, *picture);
}

EditorApp::EditorApp(Session& session, bool headless) : session_(session), headless_(headless), host_(editor_host_desc(headless)), theme_path_(editor_theme_path()) {
    session_.frame_loop = true;
    session_.paint_scene_aids = [this](std::uint32_t width, std::uint32_t height, float scale, std::vector<std::uint8_t>& rgba, std::string& why) {
        ui::Element* canvas = nullptr;
        for (const auto& w : host_.windows()) if (ui::Element* panel = content(*w, "viewport"); panel != nullptr && canvas == nullptr) canvas = panel->find("viewport-canvas");
        if (canvas == nullptr || !canvas->on_paint) { why = "the Scene view is not open"; return false; }
        ui::Document doc;
        doc.set_size(static_cast<float>(ui::layout_extent(width, scale)), static_cast<float>(ui::layout_extent(height, scale)));
        ui::Element& all = add_child(doc.root(), "Canvas", "picture", "");
        for (const auto& [property, value] : {std::pair<const char*, const char*>{"width", "100%"}, {"height", "100%"}}) all.set_inline_property(property, value);
        SceneView& view = scene_view(session_);
        all.on_paint = [&](ui::Element&, ui::DrawList& out, const ui::Rect& r) { view.set_scale(scale); canvas->on_paint(*canvas, out, r); view.set_size(width, height); };
        (void)doc.update();
        { ui::DrawList marks; host_.painter().paint(doc, marks); }  // hands the view its marks for this size
        return view.picture(nullptr, true, false, why) &&
               ui::render_document_to_image(*host_.device(), doc, host_.painter(), width, height, rgba, why, ui::Color::rgba(0, 0, 0, 1), [&](ui::CanvasRenderer& r) { show_scene_picture(r, view.shown_picture()); show_annotated_picture(r, true); }, scale);
    };
    if (!headless_) session_.copy_picture = &platform::set_clipboard_picture;
    session_.watch_in_background = !headless;  // a headless editor sees a change at the frame that looks for it
    session_.sync_layout_hook = [this] {
        capture_floating_geometry();
        session_.layout = layout_.to_json();
    };
    session_.maximise_target_hook = [this]() -> std::string {
        if (!hovered_panel_.empty() && layout_.contains(hovered_panel_)) return hovered_panel_;
        if (!host_.windows().empty() && host_.main_window().doc != nullptr) {
            if (ui::Element* f = host_.main_window().doc->focused()) {
                for (ui::Element* p = f; p != nullptr; p = p->parent())
                    if (p->name().starts_with("panel-")) {
                        const std::string cand = p->name().substr(6);
                        if (layout_.contains(cand)) return cand;
                    }
            }
        }
        if (layout_.contains("viewport")) return "viewport";
        const auto all = layout_.panels();
        return all.empty() ? std::string() : all.front();
    };
}
EditorApp::~EditorApp() {
    end_file_question(session_);
    capture_floating_geometry();
    session_.layout = layout_.to_json();
    session_.sync_layout_hook = nullptr;
    session_.maximise_target_hook = nullptr;
    session_.copy_picture = nullptr;
    session_.paint_scene_aids = nullptr;
    if (fly_captured_) platform::set_cursor_captured(fly_window_, false);  // a fly the editor ends in gives the pointer back
    session_.frame_loop = false;
    if (system_menus_) platform::remove_menu_bar();
    platform::set_session_end_handler(nullptr, nullptr);
    if (!headless_) core::set_work_listener(nullptr);
    session_.ask_unsaved = nullptr;
    session_.ask_recover = nullptr;
    session_.ask_give_up = nullptr;
    session_.ask_reload = nullptr;
    session_.ask_overwrite = nullptr;
    session_.ask_save_rest = nullptr;
    session_.frame_budget = nullptr;
    session_.tell_save_failed = nullptr;
    session_.ask_clear_cache = nullptr;
    session_.ask_empty_names = nullptr;
    session_.ask_fit_bounds = nullptr;
    session_.ask_delete_documents = nullptr;
    session_.ask_engine_part = nullptr;
    session_.stop();  // as play.stop does, before static destruction
    end_device_frame(this);  // the stop's services reset may have opened it through the gate
    for (const SessionHook& h : session_hook_registry.all()) if (h.device_closing != nullptr) h.device_closing(session_);
    session_.close_device_frame = nullptr;
    release_game_view(session_);  // its host draws on the device the host releases below
    if (images_ != nullptr) images_->wait_material_previews();
    if (images_) images_->views().use_device(nullptr);
    panels_.clear();
    host_.close_windows();
    release_scene_view(session_);  // it renders on the device the host releases after it
    finish_closed_streams();
}

bool EditorApp::init(std::string& error, const std::function<void(ui::HostStart)>& starts) {
    schema::set_owner_thread();
    if (theme_path_.empty()) { error = "editor theme not found (engine/editor/theme/editor.uss)"; return false; }
    if (!host_.init(error, starts)) return false;
    if (!headless_) {
        core::set_work_listener(&platform::wake_events);
        scene_view(session_).set_in_window(true);
    }
    if (!headless_) platform::set_session_end_handler([](void* user) {
        EditorApp& app = *static_cast<EditorApp*>(user);
        app.session_.end_session();
        app.request_quit();
    }, this);
    if (!headless_ && !platform::batch_mode()) bind_questions();
    make_images();
    ui::WindowHostHooks hooks;
    hooks.event = [this](ui::HostWindow* w, const platform::Event& e) { return host_event(w, e); };
    hooks.shortcut = [this](const ui::Shortcut& pressed) { return run_editor_shortcut(pressed); };
    hooks.pressure = [this](std::uint32_t tablet, float raw) { return pen_pressure(session_, tablet, raw); };
    hooks.before_paint = [this](ui::HostWindow& w) { scene_view(session_).set_scale(w.dpi); };
    hooks.after_paint = [this](ui::HostWindow& w, const ui::DrawList& list) { images_->views().painted(w, list); };
    hooks.upload = [this](ui::CanvasRenderer& r, bool offscreen) {
        for (const std::uint64_t key : images_->thumbs().take_dropped()) r.textures().forget(key);
        for (const EditorImageProvider::Pending& p : images_->take_pending()) {
            if (p.remove) r.textures().forget(p.key);
            else if (p.replace) r.update_image(p.key, p.width, p.height, p.rgba);
            else r.register_image(p.key, p.width, p.height, p.rgba);
        }
        show_annotated_picture(r, false);
        if (offscreen) images_->views().show(r);
        if (offscreen) show_scene_picture(r, scene_view(session_).shown_picture());
        if (offscreen) show_camera_preview(r, session_);
        if (offscreen && game_view(session_).target().valid()) r.set_external_image(kGameViewImageKey, game_view(session_).target());
    };
    // Game View presented before the windows; SceneView renders at most once per EditorApp::frame across all open windows.
    hooks.in_frame = [this](ui::CanvasRenderer& r) {
        images_->views().draw(r);
        if (const rhi::TextureHandle t = game_view(session_).target(); t.valid()) r.set_external_image(kGameViewImageKey, t);
        SceneView& view = scene_view(session_);
        if (!view.wanted()) return;
        view.use_device(host_.device());
        if (!scene_rendered_this_frame_ && view.stale()) {
            std::string view_error;
            if (!view.render_in_frame(view_error) && view_error != view_error_) { view_error_ = view_error; core::emit(core::Severity::Warning, "viewport", view_error); }
            scene_rendered_this_frame_ = true;
        }
        show_scene_picture(r, view.first_picture_comes() ? rhi::TextureHandle{} : view.shown_picture());
        show_camera_preview(r, session_);
    };
    hooks.before_picture = [this](ui::HostWindow&) {
        images_->views().picture();
        SceneView& view = scene_view(session_);
        if (view.wanted()) {
            view.use_device(host_.device());
            if (headless_) edit_systems(session_).wait_checked();
            std::string view_error;
            if (!view.render_whole(view_error)) core::emit(core::Severity::Warning, "viewport", view_error);
        }
        GameView& game = game_view(session_);
        if (game.stale()) { std::string game_error; if (!game.render_whole(game_error)) core::emit(core::Severity::Warning, "game", game_error); }
    };
    hooks.begin_frame = [this] { open_device_frame(this); };
    session_.close_device_frame = [this] { end_device_frame(this); };
    session_.ask_changed_files = [](const std::string& files, bool edited) -> std::optional<FilesChoice> {
        platform::MessageBoxDesc box;
        const std::string text = edited ? "These files were edited since:\n" + files + "\n\nYes takes them along and keeps their content for the way back, No leaves them as they are, Cancel changes nothing."
                                        : "The files of this step cannot go back:\n" + files + "\n\nOK leaves all its files as they are and goes on, Cancel changes nothing.";
        box.title = edited ? "Files Edited Since" : "Files Cannot Go Back";
        box.text = text;
        box.kind = platform::MessageKind::Question;
        box.buttons = edited ? platform::MessageButtons::YesNoCancel : platform::MessageButtons::OkCancel;
        const platform::MessageResult answer = platform::message_box(box);
        if (!edited) return answer == platform::MessageResult::Ok ? std::optional<FilesChoice>(FilesChoice::Skip) : std::nullopt;
        return answer == platform::MessageResult::Yes ? std::optional<FilesChoice>(FilesChoice::Replace) : answer == platform::MessageResult::No ? std::optional<FilesChoice>(FilesChoice::Leave) : std::nullopt;
    };
    session_.tell_recovered = [](const std::string& text) {
        platform::MessageBoxDesc box;
        box.title = "Files Restored";
        box.text = text;
        box.kind = platform::MessageKind::Warning;
        (void)platform::message_box(box);
    };
    if (!headless_ && !platform::batch_mode()) {
        session_.ask_give_up = [](const std::string& text) {
            const std::string question = text + "\n\nOK gives the step up: its files stay as they are, its kept copies stay in the project's cache, and you can save again. Cancel keeps it open.";
            platform::MessageBoxDesc box;
            box.title = "Give Up a File Step?";
            box.text = question;
            box.kind = platform::MessageKind::Warning;
            box.buttons = platform::MessageButtons::OkCancel;
            box.safe_default = true;
            return platform::message_box(box) == platform::MessageResult::Ok;
        };
        session_.ask_engine_pin = [](const core::EnginePinCheck& check) -> Session::EnginePinChoice {
            platform::MessageBoxDesc box;
            box.title = "This project was made with another version of JAGE";
            const Session::EnginePinQuestion question = Session::engine_pin_question(check, core::current_engine_pin().present);
            box.text = question.text;
            box.kind = platform::MessageKind::Warning;
            box.buttons = question.buttons;
            box.safe_default = true;
            const platform::MessageResult r = platform::message_box(box);
            if (r == platform::MessageResult::Yes || r == platform::MessageResult::Ok) return question.accept;
            if (r == platform::MessageResult::No) return Session::EnginePinChoice::OpenWithItsEngine;
            return Session::EnginePinChoice::Cancel;
        };
    }
    hooks.end_frame = [this] { end_device_frame(this); };
    host_.set_hooks(std::move(hooks));
    give_game_view_the_device();
    if (!session_.layout.is_null()) (void)layout_.from_json(session_.layout);
    system_menus_ = !headless_ && install_system_menus();
    rebuild_ = true;
    return true;
}

void EditorApp::make_images() {
    images_ = std::make_shared<EditorImageProvider>(session_, headless_);
    images_->views().use_device(host_.device());
    host_.painter().set_image_provider(images_);
}

void EditorApp::give_game_view_the_device() {
    if (host_.device() != nullptr) game_view(session_).use_device(host_.device(), GameView::FrameOwner{&EditorApp::open_device_frame, &EditorApp::end_device_frame, this});
}

bool EditorApp::renew_device() {
    // a stroke under the button is an undo step before the copy is written and its tool goes with the device
    if (TerrainEditing* t = scene_view(session_).terrain_editing(); t != nullptr) t->lose_release();
    const std::int64_t now = platform::monotonic_ns();
    if (lost_at_ns_ != 0 && now - lost_at_ns_ < kSecondLossNs) {
        session_.log(core::Severity::Error, "editor", "the new graphics device was lost within a minute, no further one is made");
        return false;
    }
    lost_at_ns_ = now;
    const std::string reason = device_lost_;
    std::string error;
    // the copy first: a new device can end the process as the old one did
    if (session_.autosave_enabled && session_.has_unsaved_changes() && !session_.write_recovery_copy(error)) session_.log(core::Severity::Warning, "editor", error);
    end_device_frame(this);
    game_view(session_).use_device(nullptr, {});
    const bool played = session_.playing();
    if (played) session_.stop();
    if (images_) images_->views().use_device(nullptr);
    scene_view(session_).use_device(nullptr);
    finish_closed_streams();  // a closed project's too
    end_device_frame(this);  // letting go of the views can have opened one
    if (images_ != nullptr) images_->wait_material_previews();
    error.clear();
    if (!host_.renew_device(error)) {
        device_lost_ = reason + "; no new device: " + error;
        return false;
    }
    make_images();
    give_game_view_the_device();
    if (host_.renderer() != nullptr) scene_view(session_).use_device(host_.device());
    device_lost_.clear();
    view_error_.clear();
    game_error_.clear();
    rebuild_ = true;
    if (played) session_.log(core::Severity::Warning, "play", "play mode stopped: the graphics device was lost, press Play to start again");
    session_.log(core::Severity::Warning, "editor", "the graphics device was lost: " + reason + "; the editor made a new one and goes on, nothing you edited is lost");
    return true;
}

bool EditorApp::open_project(std::string_view folder, std::string& error) {
    // a streamed world of the preferences opens on the editor's own device, not on one the first frame replaces
    if (host_.renderer() != nullptr) scene_view(session_).use_device(host_.device());
    if (!session_.open_project(folder, error)) return false;
    project_changed();
    return true;
}

bool EditorApp::open_project_beside(std::string_view folder, std::string& error) {
    if (host_.renderer() != nullptr) scene_view(session_).use_device(host_.device());
    if (!session_.open_project_beside(folder, error)) return false;
    if (session_.has_project() && session_.project_opening() == nullptr) project_changed();
    return true;
}

void EditorApp::project_changed() {
    JAGE_PROFILE_ZONE("editor.project-changed", "editor");
    if (images_) images_->views().retain({}, host_.renderer());
    framed_project_ = session_.project_revision();
    rebuild_ = true;
    if (!session_.has_project()) { if (session_.project_opening() == nullptr) session_.created_from.clear(); return; }
    platform::set_data_path(session_.project()->folder());
    close_floating_windows();
    const bool first = session_.first_open();
    if (first) layout_.reset_default();
    else if (!session_.layout.is_null()) (void)layout_.from_json(session_.layout);
    // packages the reader refused: the Packages page with its prompt to resolve and restore them or to open without them
    if (!session_.package_refusal().empty() || !editor_code(session_).installed.missing().empty()) session_.window_request = "show:packages";
    std::string error;
    // a world the preferences open is checked in the background: its open makes its document active
    {
        const CallerMarksScope as_opener(session_.opened_by());
        session_.open_start_scene();
        session_.stream_active_world(first);
    }
    // the template a project was created from places the camera once and stays in its preferences
    const std::string created_from = std::move(session_.created_from);
    session_.created_from.clear();
    if (first && !created_from.empty()) {
        Camera camera = session_.camera;
        if (!template_camera(created_from, camera, error)) session_.log(core::Severity::Warning, "editor", "--created-from " + created_from + " is ignored: " + error);
        else {
            if (project_view_is_2d(session_)) {
                camera.mode_2d = true;
                camera.orthographic = true;
                camera.yaw = 0.0f;
                camera.pitch = 0.0f;
                session_.tool = "rect";
            }
            session_.camera = camera;
            if (OpenDocument* d = session_.active()) d->camera = camera;
            session_.camera_moved();
            session_.template_id = created_from;
            if (!session_.save_preferences(error)) session_.log(core::Severity::Warning, "editor", error);
        }
    }
    session_.offer_recovery();
    session_.clear_leftovers();
    if (session_.persons_run) remember_project(session_);
    // the tour in a window a person opened, until it was finished or skipped once
    if (tour_starts_by_itself(session_.persons_run, headless_, tour_user_state(session_))) {
        if (!tour_start(session_, true, error)) session_.log(core::Severity::Info, "editor", "no tour: " + error);
    }
}

Panel* EditorApp::panel(std::string_view id) JAGE_LIFETIMEBOUND {
    auto it = panels_.find(std::string(id));
    if (it != panels_.end()) return it->second.get();
    std::unique_ptr<Panel> p = make_panel(id);
    if (!p) p = make_project_panel(session_, id);
    if (p == nullptr) return nullptr;
    Panel* raw = p.get();
    raw->choose = [this](std::string_view command, const Value& params) { choice_ = std::make_unique<Choice>(Choice{std::string(command), params}); };
    panels_[std::string(id)] = std::move(p);
    return raw;
}

void EditorApp::set_size(std::uint32_t width, std::uint32_t height) { host_.set_size(width, height); rebuild_ = true; }
void EditorApp::set_dpi(float scale) { host_.set_dpi(scale); rebuild_ = true; }
void EditorApp::handle_event(const platform::Event& e) { host_.handle_event(e); }
void EditorApp::handle_event(ui::HostWindow& w, const platform::Event& e) { host_.handle_event(w, e); }

// ---- building the chrome ---------------------------------------------------------

namespace {
std::string drop_preview_caption(DockDropKind kind) {
    switch (kind) {
        case DockDropKind::Left: return "Dock Left";
        case DockDropKind::Right: return "Dock Right";
        case DockDropKind::Top: return "Dock Top";
        case DockDropKind::Bottom: return "Dock Bottom";
        case DockDropKind::Tab: return "Dock as Tab";
        case DockDropKind::Floating: return "Detach as Floating Window";
        case DockDropKind::None: return {};
    }
    return {};
}
std::string px_str(float v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1fpx", static_cast<double>(v));
    return buf;
}
}  // namespace

std::string EditorApp::panel_under_point(ui::HostWindow& w, float x, float y) const {
    if (w.doc == nullptr) return {};
    ui::Element* dock_root = w.doc->root().find("dock-root");
    if (dock_root == nullptr) return {};
    std::string found;
    dock_root->visit([&](const ui::Element& e) {
        if (!found.empty() || !e.name().starts_with("group-")) return;
        if (!e.box().world.contains(x, y)) return;
        for (const ui::ElementPtr& c : e.children())
            if (c->name().starts_with("panel-")) { found = c->name().substr(6); break; }
    });
    return found;
}

void EditorApp::remove_drop_preview(const ui::HostWindow* keep) {
    for (const auto& w : host_.windows()) {
        if (w.get() == keep || w->doc == nullptr) continue;
        if (ui::Element* prev = w->doc->root().find("dock-drop-preview")) {
            w->doc->release(prev);
            (void)w->doc->root().remove(prev);
            w->dirty = true;
        }
    }
}

void EditorApp::clear_tab_drag_preview() {
    remove_drop_preview(nullptr);
    drag_tab_.clear();
    drag_active_ = false;
    drag_window_ = nullptr;
    drag_preview_ = DockDropTarget{};
}

// The window a dragged tab is over, with the pointer in its points: the one the drag began in, else a floating one, else the main one.
ui::HostWindow& EditorApp::window_under_drag(ui::HostWindow& from, float& x, float& y) {
    const auto inside = [](const ui::HostWindow& o, float px, float py) {
        return px >= 0.0f && py >= 0.0f && px < static_cast<float>(o.points_width()) && py < static_cast<float>(o.points_height());
    };
    if (inside(from, x, y)) return from;
    const auto& windows = host_.windows();
    for (std::size_t i = windows.size(); i-- > 0;) {
        ui::HostWindow& o = *windows[i];
        if (&o == &from || o.doc == nullptr) continue;
        // the system knows where the pointer is over a real window; a headless one lies where its place says
        float px = x + static_cast<float>(from.x - o.x), py = y + static_cast<float>(from.y - o.y);
        if (o.window != 0) {
            if (platform::WindowState st; platform::window_state(o.window, st) && (!st.visible || st.occluded)) continue;
            platform::mouse_position(o.window, px, py);
        }
        if (!inside(o, px, py)) continue;
        x = px;
        y = py;
        return o;
    }
    return from;
}

void EditorApp::update_tab_drag_preview(ui::HostWindow& from, std::string_view pid, float x, float y) {
    drag_preview_ = DockDropTarget{};
    ui::HostWindow& w = window_under_drag(from, x, y);
    remove_drop_preview(&w);
    if (w.doc == nullptr) return;
    ui::Element& root = w.doc->root();
    ui::Element* dock_root = root.find("dock-root");
    if (dock_root == nullptr) return;
    const ui::Rect dr = dock_root->box().world;
    const bool inside_dock = dr.contains(x, y);
    if (inside_dock && !layout_.is_maximised()) {
        const ui::Element* hit_group = nullptr;
        std::string active_panel;
        dock_root->visit([&](const ui::Element& e) {
            if (hit_group != nullptr || !e.name().starts_with("group-")) return;
            if (!e.box().world.contains(x, y)) return;
            for (const ui::ElementPtr& c : e.children())
                if (c->name().starts_with("panel-")) { hit_group = &e; active_panel = c->name().substr(6); break; }
        });
        if (hit_group != nullptr && !active_panel.empty()) {
            const ui::Rect gr = hit_group->box().world;
            const DockNode* src_node = layout_.find_panel(pid);
            const DockNode* dst_node = layout_.find_panel(active_panel);
            const bool same_group = (src_node != nullptr && src_node == dst_node);
            std::string target_id = active_panel;
            bool single_self = false;
            if (same_group) {
                if (src_node->tabs.size() <= 1) {
                    single_self = true;
                } else {
                    for (const std::string& t : src_node->tabs)
                        if (t != pid) { target_id = t; break; }
                }
            }
            const ui::Element* bar = nullptr;
            for (const ui::ElementPtr& c : hit_group->children())
                if (c->has_class("jage-tabs") && c->box().world.contains(x, y)) bar = c.get();
            if (bar != nullptr && !single_self) {
                // on the tab bar the dragged tab takes its place among the tabs
                const ui::Rect br = bar->box().world;
                std::size_t index = 0, tabs = 0;
                float left = br.x, end = br.x;
                for (const ui::ElementPtr& c : bar->children()) {
                    if (!c->name().starts_with("tab-")) continue;
                    const ui::Rect t = c->box().world;
                    if (x >= t.x + t.width * 0.5f) index = tabs + 1;
                    else if (index == tabs) left = t.x;
                    end = t.x + t.width;
                    ++tabs;
                }
                drag_preview_.kind = DockDropKind::Tab;
                drag_preview_.bar = true;
                drag_preview_.index = index;
                drag_preview_.target_panel = target_id;
                drag_preview_.x = (index < tabs ? left : end) - 1.5f;
                drag_preview_.y = br.y;
                drag_preview_.width = 3.0f;
                drag_preview_.height = br.height;
            } else {
                DockDropTarget zone = compute_dock_drop_zone(gr.x, gr.y, gr.width, gr.height, x, y, target_id, single_self);
                if (same_group && zone.kind == DockDropKind::Tab) zone = DockDropTarget{};
                drag_preview_ = std::move(zone);
            }
        }
    } else if (!inside_dock) {
        const float win_w = static_cast<float>(w.points_width());
        const float win_h = static_cast<float>(w.points_height());
        const float fw = std::min(300.0f, std::max(180.0f, win_w * 0.30f));
        const float fh = std::min(200.0f, std::max(120.0f, win_h * 0.28f));
        drag_preview_.kind = DockDropKind::Floating;
        drag_preview_.width = fw;
        drag_preview_.height = fh;
        drag_preview_.x = std::clamp(x - fw * 0.5f, 8.0f, std::max(8.0f, win_w - fw - 8.0f));
        drag_preview_.y = std::clamp(y - 24.0f, 8.0f, std::max(8.0f, win_h - fh - 8.0f));
    }

    ui::Element* prev = root.find("dock-drop-preview");
    if (drag_preview_.kind == DockDropKind::None) {
        if (prev != nullptr) {
            w.doc->release(prev);
            (void)root.remove(prev);
            w.dirty = true;
        }
        return;
    }
    if (prev == nullptr) {
        prev = &add_child(root, "VisualElement", "dock-drop-preview", "jage-drop-preview");
        prev->set_picking(false);
        ui::Element& lbl = add_child(*prev, "Label", "dock-drop-preview-label", "jage-drop-preview__badge");
        lbl.set_picking(false);
    }
    const char* mod = drag_preview_.bar ? "jage-drop-preview jage-drop-preview--bar"
        : drag_preview_.kind == DockDropKind::Tab ? "jage-drop-preview jage-drop-preview--tab"
        : drag_preview_.kind == DockDropKind::Floating ? "jage-drop-preview jage-drop-preview--float"
        : "jage-drop-preview jage-drop-preview--edge";
    prev->set_attribute("class", mod);
    prev->set_inline_property("left", px_str(drag_preview_.x));
    prev->set_inline_property("top", px_str(drag_preview_.y));
    prev->set_inline_property("width", px_str(drag_preview_.width));
    prev->set_inline_property("height", px_str(drag_preview_.height));
    if (ui::Element* lbl = prev->find("dock-drop-preview-label")) lbl->set_text(drop_preview_caption(drag_preview_.kind));
    (void)w.doc->update();
    w.dirty = true;
}

void EditorApp::build_tab_group(ui::HostWindow& w, ui::Element& parent, DockNode& node, bool maximised_view) {
    ui::Element& group = add_child(parent, "VisualElement", "group-" + std::to_string(node.id), "jage-dock-group");
    ui::Element& tabs = add_child(group, "VisualElement", "", "jage-tabs");
    ui::HostWindow* win_ptr = &w;
    for (std::size_t i = 0; i < node.tabs.size(); ++i) {
        const PanelInfo* info = panel_info(node.tabs[i], &session_);
        ui::Element& tab = add_child(tabs, "Button", "tab-" + node.tabs[i], i == node.active ? "jage-tab jage-tab--active" : "jage-tab", info != nullptr ? std::string(info->title) : node.tabs[i]);
        const std::string pid = node.tabs[i];
        tab.on_click = [this, pid](ui::Element&) { (void)layout_.activate(pid); rebuild_ = true; };
        // Drag a tab to show live drop preview (edge split, center tab, or floating window); double-click toggles maximise.
        tab.on_pointer = [this, pid, win_ptr](ui::Element&, const ui::PointerEventRef& ev) {
            if (ev.kind == "down") {
                if (ev.button != static_cast<int>(ui::PointerButton::Left)) return;
                const std::int64_t now = platform::monotonic_ns();
                if (last_tab_click_ == pid && now - last_tab_click_ns_ < 400'000'000LL) {
                    last_tab_click_.clear();
                    last_tab_click_ns_ = 0;
                    clear_tab_drag_preview();
                    (void)maximise_panel(pid);
                    return;
                }
                last_tab_click_ = pid;
                last_tab_click_ns_ = now;
                drag_tab_ = pid;
                drag_active_ = false;
                drag_window_ = win_ptr;
                drag_start_x_ = ev.x;
                drag_start_y_ = ev.y;
                return;
            }
            if (ev.kind == "cancel") {
                if (drag_tab_ == pid) clear_tab_drag_preview();
                return;
            }
            if (ev.kind == "move" && drag_tab_ == pid && win_ptr != nullptr) {
                const float dx = ev.x - drag_start_x_, dy = ev.y - drag_start_y_;
                if (!drag_active_ && std::hypot(dx, dy) < 6.0f) return;
                drag_active_ = true;
                last_tab_click_.clear();
                last_tab_click_ns_ = 0;
                update_tab_drag_preview(*win_ptr, pid, ev.x, ev.y);
                return;
            }
            if (ev.kind != "up" || drag_tab_ != pid) return;
            const bool dragged = drag_active_;
            if (dragged && win_ptr != nullptr) update_tab_drag_preview(*win_ptr, pid, ev.x, ev.y);
            const DockDropTarget drop = drag_preview_;
            clear_tab_drag_preview();
            if (!dragged) { (void)layout_.activate(pid); rebuild_ = true; return; }
            if (drop.kind == DockDropKind::None) return;
            if (drop.kind == DockDropKind::Floating) {
                const float fx = static_cast<float>(win_ptr != nullptr ? win_ptr->x : 0) + ev.x - 120.0f;
                const float fy = static_cast<float>(win_ptr != nullptr ? win_ptr->y : 0) + ev.y - 24.0f;
                (void)undock_panel_at(pid, fx, fy, 480.0f, 360.0f);
                return;
            }
            const DockEdge edge = drop.kind == DockDropKind::Left ? DockEdge::Left
                : drop.kind == DockDropKind::Right ? DockEdge::Right
                : drop.kind == DockDropKind::Top ? DockEdge::Top
                : drop.kind == DockDropKind::Bottom ? DockEdge::Bottom
                : DockEdge::Center;
            if (drop.bar ? layout_.dock_tab(pid, drop.target_panel, drop.index) : layout_.dock(pid, drop.target_panel, edge)) {
                session_.layout = layout_.to_json();
                rebuild_ = true;
            }
        };
    }
    ui::Element& spacer = add_child(tabs, "VisualElement", "", "jage-grow");
    (void)spacer;
    if (!node.tabs.empty()) {
        const std::string active = node.tabs[std::min(node.active, node.tabs.size() - 1)];
        if (maximised_view) {
            ui::Element& restore = add_child(tabs, "Button", "restore-" + active, "jage-tab-maximised", "Restore (Shift+Space)");
            restore.on_click = [this, active](ui::Element&) { (void)maximise_panel(active); };
        }
        if (active == "inspector") {
            const bool locked = session_.inspector_lock() != nullptr;
            ui::Element& lock = add_icon_button(tabs, "lock-inspector", locked ? Icon::Lock : Icon::Unlock, locked ? "Unlock: follow the selection" : "Lock on the shown object", "jage-tab-action");
            lock.on_click = [this](ui::Element&) { (void)session_.run("inspector.lock", Value(core::json::Object{{"toggle", Value(true)}})); };
        }
        const PanelEntry* registered = panel_registry.find(active);
        const std::string page(registered != nullptr ? registered->page : std::string_view());
        if (const int chapter = panel_chapter(active); chapter > 0 || !page.empty()) {
            ui::Element& help = add_icon_button(tabs, "help-" + active, Icon::Help, page.empty() ? "Manual chapter " + std::to_string(chapter) : "Page " + page, "jage-tab-action");
            help.on_click = [this, active](ui::Element&) { (void)session_.run("help.manual", Value(core::json::Object{{"panel", Value(active)}})); };
        }
        ui::Element& undock = add_icon_button(tabs, "undock-" + active, Icon::Undock, "Undock into a window", "jage-tab-action");
        undock.on_click = [this, active](ui::Element&) { (void)undock_panel(active); };
        ui::Element& close = add_icon_button(tabs, "close-" + active, Icon::Close, "Close the tab", "jage-tab-action");
        close.on_click = [this, active](ui::Element&) { (void)layout_.close(active); session_.layout = layout_.to_json(); rebuild_ = true; };
        ui::Element& content = add_child(group, "VisualElement", "panel-" + active, "jage-panel jage-grow");
        contents_[&w].emplace_back(active, &content);
        if (Panel* p = panel(active)) {
            // a panel that comes from behind another tab or from another window has no focus to go on with
            if (std::ranges::find(stood_, active) == stood_.end()) p->open_pickers.reset();
            content.clear_children();
            p->build(session_, content);
            p->built_version = session_.version();
            p->dirty = false;
        }
    }
}

void EditorApp::build_node(ui::HostWindow& w, ui::Element& parent, DockNode& node) {
    if (node.leaf()) { build_tab_group(w, parent, node); return; }
    ui::Element& split = add_child(parent, "VisualElement", "split-" + std::to_string(node.id), node.split == DockSplit::Horizontal ? "jage-split jage-split--h" : "jage-split jage-split--v");
    ui::Element& first = add_child(split, "VisualElement", "", "jage-split__child");
    first.set_inline_property("flex-grow", std::to_string(node.ratio));
    first.set_inline_property("flex-basis", "0");
    build_node(w, first, *node.first);
    ui::Element& handle = add_child(split, "VisualElement", "handle-" + std::to_string(node.id), node.split == DockSplit::Horizontal ? "jage-splitter jage-splitter--h" : "jage-splitter jage-splitter--v");
    handle.set_picking(true);
    handle.set_pick_margin(kSplitterMargin);
    const std::uint32_t sid = node.id;
    const bool horizontal = node.split == DockSplit::Horizontal;
    handle.on_pointer = [this, sid, horizontal](ui::Element& e, const ui::PointerEventRef& ev) {
        if (ev.kind == "down") { drag_split_ = sid; return; }
        if (ev.kind == "up" || ev.kind == "cancel") { drag_split_ = 0; rebuild_ = true; return; }
        if (ev.kind != "move" || drag_split_ != sid) return;
        const ui::Rect r = e.parent()->box().world;
        const float t = horizontal ? (ev.x - r.x) / std::max(1.0f, r.width) : (ev.y - r.y) / std::max(1.0f, r.height);
        if (layout_.set_ratio(sid, t)) { if (ui::Element* f = e.parent()->child(0)) f->set_inline_property("flex-grow", std::to_string(std::clamp(t, 0.05f, 0.95f))); if (ui::Element* s = e.parent()->child(2)) s->set_inline_property("flex-grow", std::to_string(1 - std::clamp(t, 0.05f, 0.95f))); }
    };
    ui::Element& second = add_child(split, "VisualElement", "", "jage-split__child");
    second.set_inline_property("flex-grow", std::to_string(1 - node.ratio));
    second.set_inline_property("flex-basis", "0");
    build_node(w, second, *node.second);
}

namespace {
// The status bar's text: a message in one line (console_summary), at most kStatusBytes of it.
std::string status_line(std::string_view message) {
    constexpr std::size_t kStatusBytes = 160;
    const std::string line = console_summary(message);
    if (line.size() <= kStatusBytes) return line;
    std::size_t cut = kStatusBytes;
    while (cut > 0 && (static_cast<unsigned char>(line[cut]) & 0xC0) == 0x80) --cut;  // never inside a UTF-8 sequence
    return line.substr(0, cut) + "\xE2\x80\xA6";
}
}  // namespace

// The status bar: the last error until it is read, else the newest message for a few seconds; the running work; the edits.
const ConsoleEntry* EditorApp::status_entry() const {
    if (const ConsoleEntry* error = session_.unread_error(); error != nullptr) return error;
    return status_age_ >= kStatusSeconds ? nullptr : session_.last_said();
}

std::string EditorApp::status_key() const {
    const ConsoleEntry* shown = status_entry();
    std::string key = shown == nullptr ? "ready" + tool_hint(session_) : (session_.unread_error() != nullptr ? "e" : "m") + std::to_string(shown->sequence);
    key += "|" + session_.project_save_state() + (work_open_ ? "|open" : "|") + (session_.agent_working() ? "|agent" : "");  // the edit count repaints in place (frame)
    for (const Session::RunningWork& w : session_.running_work()) key += "|" + w.id + w.step + (w.cancel_asked ? "x" : "") + work_amount(w);
    return key;
}

std::string EditorApp::work_amount(const Session::RunningWork& w) {
    if (w.total == 0) return std::to_string(core::saturate_cast<int>(std::floor(std::max(0.0, w.seconds)))) + " s";
    const std::uint64_t done = std::min(w.done, w.total);
    return std::to_string((done * 100u) / w.total) + " %";
}

void EditorApp::build_work(ui::Element& parent, const Session::RunningWork& w, const std::string& name) {
    ui::Element& row = add_child(parent, "VisualElement", name, "jage-status__work");
    const std::string step = w.step.empty() ? std::string() : status_line(w.step);
    const std::string label = step.empty() ? w.title : step.starts_with(w.title + ": ") ? step : w.title + ": " + step;
    add_child(row, "Label", name + "-text", "jage-status__worktext", label);
    if (w.total != 0) {
        ui::Element& track = add_child(row, "VisualElement", name + "-bar", "jage-status__track");
        add_child(track, "VisualElement", name + "-fill", "jage-status__fill").set_inline_property("width", std::to_string(100.0 * static_cast<double>(std::min(w.done, w.total)) / static_cast<double>(w.total)) + "%");
    }
    add_child(row, "Label", name + "-amount", "jage-dim", work_amount(w));
    if (!w.cancellable) return;
    ui::Element& cancel = add_child(row, "Button", name + "-cancel", "jage-status__cancel", w.cancel_asked ? "Stopping" : "Cancel");
    cancel.set_enabled(!w.cancel_asked);
    cancel.on_click = [this, id = w.id](ui::Element&) { (void)session_.run("work.cancel", Value(core::json::Object{{"id", Value(id)}})); };
}

void EditorApp::show_status(ui::Element& bar) {
    status_key_ = status_key();
    const ConsoleEntry* shown = status_entry();
    const std::size_t level = shown != nullptr ? console_level(shown->severity) : 0;
    const std::string hint = tool_hint(session_);
    ui::Element& text = add_child(bar, "Label", "status-text", std::string("jage-grow jage-status__text ") + (level == 2 ? "jage-console--error" : level == 1 ? "jage-console--warning" : "jage-dim"), shown != nullptr ? status_line(shown->message) : hint.empty() ? std::string("ready") : status_line(hint));
    text.set_picking(shown != nullptr);
    if (shown != nullptr)
        text.on_click = [this, sequence = shown->sequence, level](ui::Element&) {
            if (const std::string picture = picture_of_note(session_, sequence); !picture.empty()) {
                std::string error;
                if (start_tool(session_, ToolStart{"the file manager", {}, ToolProgram::FileManager, {}, {picture}}, error) == 0) session_.log(core::Severity::Warning, "editor", error);
                return;
            }
            // ensure the clicked entry's severity filter is enabled so Console can show and select it
            const char* const keys[3] = {"info", "warning", "error"};
            const bool on[3] = {session_.console_view.info, session_.console_view.warning, session_.console_view.error};
            if (!on[level]) (void)session_.run("console.view", Value(core::json::Object{{keys[level], Value(true)}}));
            (void)session_.run("console.select", Value(core::json::Object{{"sequence", Value(static_cast<std::int64_t>(sequence))}}));
            (void)show_panel("console");
        };
    if (session_.agent_working()) add_child(bar, "Label", "status-agent", "jage-dim jage-status__work", "Agent is working");
    const std::vector<Session::RunningWork> running = session_.running_work();
    if (!running.empty()) build_work(bar, running.front(), "status-work");
    else add_child(bar, "Label", "status-work-idle", "jage-dim", "");
    if (running.size() > 1) {
        ui::Element& more = add_child(bar, "Button", "status-work-more", "jage-status__cancel", work_open_ ? "Hide" : "+" + std::to_string(running.size() - 1));
        more.set_attribute("tooltip", "Everything that runs now");
        more.on_click = [this](ui::Element&) { work_open_ = !work_open_; };
    } else work_open_ = false;
    if (work_open_) {
        ui::Element& list = add_child(bar, "VisualElement", "status-work-list", "jage-status__list");
        for (std::size_t i = 1; i < running.size(); ++i) build_work(list, running[i], "status-work-" + std::to_string(i));
    }
    if (const std::string saving = session_.project_save_state(); !saving.empty()) add_child(bar, "Label", "status-save", "jage-dim", saving);
    add_child(bar, "Label", "status-edits", "jage-dim", std::to_string(session_.edit_count()) + " edits");
    if (session_.in_window()) add_child(bar, "Label", "status-memory", "jage-dim", memory_text()).set_attribute("tooltip", "Memory the editor holds; memory.show lists the parts");
}

std::string EditorApp::memory_text() {
    char text[48];
    std::snprintf(text, sizeof text, "%.1f GB", static_cast<double>(platform::resident_bytes()) / 1e9);
    return text;
}

ui::Element* EditorApp::content(const ui::HostWindow& w, std::string_view id) const noexcept {
    const auto shown = contents_.find(&w);
    if (shown == contents_.end()) return nullptr;
    for (const auto& [panel_id, element] : shown->second) if (panel_id == id) return element;
    return nullptr;
}

void EditorApp::build_window(ui::HostWindow& w) {
    ui::Document& doc = *w.doc;
    // hover goes with the old tree; focus, scroll offsets and a held button go over to the new one
    doc.rebuild(doc.root(), [&](ui::Element&) { fill_window(w); });
    doc.set_size(static_cast<float>(w.points_width()), static_cast<float>(w.points_height()));
    (void)doc.update();
    for (auto& [id, p] : panels_) if (ui::Element* shown = content(w, id)) p->restored(session_, *shown);
    if (w.tag == static_cast<std::size_t>(-1)) place_tour(w);
    if (w.tag == static_cast<std::size_t>(-1)) focus_overlay();
}

void EditorApp::fill_window(ui::HostWindow& w) {
    ui::Element& root = w.doc->root();
    stood_.clear();
    for (const auto& shown : contents_[&w]) stood_.push_back(shown.first);
    contents_[&w].clear();
    root.set_attribute("class", "jage-editor");
    if (w.tag == static_cast<std::size_t>(-1)) {
        if (!system_menus_) build_menu_row(root);
        if (crash_notice_.shown()) build_crash_notice(root);
        if (const scene::Project* const opening = session_.project_opening(); opening != nullptr) {
            add_child(add_child(root, "VisualElement", "opening", "jage-start jage-grow"), "Label", "opening-project", "jage-start__title", "Opening " + opening->title() + "...");
            build_overlay(root);
            return;
        }
        if (starts_empty()) {
            start_.build(session_, root);
            build_overlay(root);
            return;
        }
        // the main toolbar under it: play, pause and step centred over the window
        build_toolbar(add_child(root, "VisualElement", "toolbar", "jage-appbar"));
        ui::Element& dock_root = add_child(root, "VisualElement", "dock-root", "jage-dock-root jage-grow");
        if (layout_.is_maximised() && layout_.contains(layout_.maximised())) {
            DockNode single;
            single.id = 999999u;
            single.tabs.push_back(layout_.maximised());
            single.active = 0;
            build_tab_group(w, dock_root, single, true);
        } else {
            build_node(w, dock_root, layout_.root());
        }
        ui::Element& status = add_child(root, "VisualElement", "status", "jage-statusbar");
        show_status(status);
        build_tour(root);
        build_overlay(root);
    } else if (const FloatingGroup* f = floating_group(w.tag)) {
        ui::Element& dock_root = add_child(root, "VisualElement", "dock-root", "jage-dock-root jage-grow");
        build_node(w, dock_root, *f->root);
    }
}

void EditorApp::look_for_crashes(std::string_view folder) {
    crash_notice_.look(folder);
    if (crash_notice_.shown()) rebuild_ = true;
}

void EditorApp::build_crash_notice(ui::Element& root) {
    crash_notice_.build(root,
        [this] {
            if (std::string error; start_tool(session_, ToolStart{"the file manager", {}, ToolProgram::FileManager, {}, {crash_notice_.report()}}, error) == 0) session_.log(core::Severity::Warning, "editor", error);
        },
        [this] {
            crash_notice_.dismiss();
            rebuild_ = true;
        });
}

// The menus inside the window, where the system has no menu bar; a press opens one, a drag to a row and its release choose it.
void EditorApp::build_menu_row(ui::Element& root) {
    ui::Element& row = add_child(root, "VisualElement", "menu", "jage-menubar");
    for (std::size_t i = 0; i < menu_bar().size(); ++i) {
        const std::string title(menu_bar()[i]);
        ui::Element& b = add_child(row, "Button", "menu-" + title, "jage-menu", title);
        b.set_focusable(false);
        b.on_click = [this, title](ui::Element&) { (void)open_menu(title); };
        b.on_pointer = [this, title](ui::Element& e, const ui::PointerEventRef& ev) {
            if (ev.kind != "down") { if (e.document() != nullptr) e.document()->menu().pointer(ev); return; }
            if (ev.button == static_cast<int>(ui::PointerButton::Left)) (void)open_menu(title);
        };
    }
}

std::vector<ui::MenuItem> EditorApp::rows_of(std::string_view menu) { return rows_of(menu, typing()); }

std::optional<EditorApp::Typing> EditorApp::typing() const {
    for (const auto& w : host_.windows())
        if (const ui::Element* f = w->doc != nullptr ? w->doc->focused() : nullptr; f != nullptr && f->type() == "TextField") return Typing{f->name(), f->caret(), f->selection_anchor()};
    return std::nullopt;
}

// While a text field is typed into, Cut, Copy and Paste are the text's, as their keys are.
std::vector<ui::MenuItem> EditorApp::rows_of(std::string_view menu, const std::optional<Typing>& typed) {
    std::vector<ui::MenuItem> rows = menu_items(session_, layout_, menu, [this](std::string_view command, const Value& params) { choose(command, params); });
    if (!typed) return rows;
    for (ui::MenuItem& m : rows)
        for (const auto& [command, key] : {std::pair{"entity.cut", ui::Key::X}, std::pair{"entity.copy", ui::Key::C}, std::pair{"entity.paste", ui::Key::V}}) {
            if (m.name != command) continue;
            m.enabled = !typed->field.empty() && (key == ui::Key::V || typed->caret != typed->anchor);
            m.tooltip = m.enabled ? std::string() : typed->field.empty() ? "This text field takes the keys alone" : "No text is selected";
            m.run = [this, at = *typed, key] { text_key(at, key); };
        }
    return rows;
}

// The menu took the focus from the field, and what its text changed may have built it again.
void EditorApp::text_key(const Typing& typed, ui::Key key) {
    for (const auto& w : host_.windows()) {
        ui::Element* f = w->doc != nullptr ? w->doc->root().find(typed.field) : nullptr;
        if (f == nullptr || f->type() != "TextField") continue;
        w->dirty = true;
        if (w->doc->focused() != f) {
            w->doc->focus(f);
            if (w->doc->focused() != f) return;
            f->set_selection(typed.caret, typed.anchor);
        }
        ui::KeyEvent chord;
        chord.key = key;
        chord.super = true;
        (void)w->doc->key_down(chord);
        return;
    }
}

bool EditorApp::open_menu(std::string_view path) {
    const std::string_view top = path.substr(0, path.find('/'));
    const auto bar = menu_bar();
    const auto at = std::ranges::find(bar, top);
    if (at == bar.end() || host_.windows().empty()) return false;
    ui::HostWindow& w = host_.main_window();
    w.dirty = true;
    ui::Menu& menu = w.doc->menu();
    if (system_menus_) menu.open(ui::Rect{}, rows_of(top));
    else {
        std::vector<ui::MenuBarEntry> entries;
        for (const std::string_view title : bar)  // the first menu takes the focus, so the next ones know the field from here
            entries.push_back(ui::MenuBarEntry{"menu-" + std::string(title), [this, title, typed = typing()] { if (title == "Tools") list_tools(); return rows_of(title, typed); }});
        menu.open_bar(std::move(entries), static_cast<std::size_t>(at - bar.begin()));
    }
    for (std::size_t start = top.size(); start < path.size();) {
        const std::size_t end = std::min(path.find('/', start + 1), path.size());
        if (!menu.open_item(path.substr(start + 1, end - start - 1))) return false;
        start = end;
    }
    return menu.is_open();
}

void EditorApp::list_tools() {
    std::string error;
    if (session_.has_project() && !start_tool_listing(session_, error)) session_.log(core::Severity::Warning, "tool", error);
    tools_shown_ = tools_menu_state(session_);
}

// The system's menu bar shows the same rows; Quit and the settings are in its application menu.
bool EditorApp::install_system_menus() {
    const auto convert = [](auto&& self, std::vector<ui::MenuItem> items) -> std::vector<platform::MenuBarItem> {
        std::vector<platform::MenuBarItem> out;
        for (ui::MenuItem& m : items) {
            if (m.name == "window.quit" || m.name == "prefs.open" || m.name == "help.about") continue;
            if (m.separator && (out.empty() || out.back().separator)) continue;
            platform::MenuBarItem b;
            b.title = std::move(m.text);
            b.tooltip = std::move(m.tooltip);
            b.shortcut = std::move(m.shortcut);
            b.separator = m.separator;
            b.enabled = m.enabled;
            b.checked = m.checked;
            b.items = self(self, std::move(m.items));
            b.run = std::move(m.run);
            out.push_back(std::move(b));
        }
        if (!out.empty() && out.back().separator) out.pop_back();
        return out;
    };
    platform::MenuBarDesc desc;
    desc.application = std::string(core::kProductName);
    desc.version = std::string(core::version_name());
    desc.settings.title = "Settings...";
    menu_preferences_ = user_preferences_revision(session_);
    settings_shortcut_ = shortcut_label(command_shortcut(session_, "prefs.open"));
    desc.settings.shortcut = settings_shortcut_;
    desc.settings.run = [this] { invoke("prefs.open", Value(core::json::Object{})); };
    for (const std::string_view title : menu_bar()) {
        platform::MenuBarMenu m;
        m.title = std::string(title);
        m.items = [this, title, convert] { return convert(convert, rows_of(title)); };
        if (title == "Tools") {
            m.opened = [this] { list_tools(); };
            m.changed = [this] {
                session_.finish_ended_background();
                const std::string state = tools_menu_state(session_);
                return std::exchange(tools_shown_, state) != state;
            };
        }
        desc.menus.push_back(std::move(m));
    }
    return platform::install_menu_bar(std::move(desc));
}

// A choice in a menu or the palette: the palette lists it first while its field is empty.
void EditorApp::choose(std::string_view command, const Value& params) {
    const Value* shown = command == "window.show" ? params.find("panel") : nullptr;
    const PanelInfo* info = shown != nullptr && shown->type() == core::json::Type::String ? panel_info(shown->as_string(), &session_) : nullptr;
    const auto* entry = find_editor_command(session_, command);
    const bool incomplete = entry && entry->extension && command_ask(session_, command, params);
    if (!incomplete && command != "edit.undo" && command != "edit.redo" && (info == nullptr || !info->overlay)) {
        Value kept = command == "view.snap" ? Value(core::json::Object{}) : params;
        if (kept.type() == core::json::Type::Object) for (const char* once : {"position", "id"}) (void)kept.erase(once);  // the place and the object of one click
        session_.note_recent(command, kept);
    }
    invoke(command, params);
}

// Runs a command a person chose in a menu, the palette or by its shortcut; one that needs a parameter asks for it first.
void EditorApp::invoke(std::string_view command, const Value& params) {
    // while an annotation is open a person's undo is its marks', never the scene's
    if ((command == "edit.undo" || command == "edit.redo") && annotating()) { (void)viewport_annotate_step(session_, command == "edit.redo"); return; }
    const CommandAsk* ask = command_ask(session_, command, params);
    if (ask == nullptr) {
        CommandResult r = session_.run(command, person_params(command, params));
        if (command == "edit.undo" || command == "edit.redo")
            when_answered(session_, std::move(r), [redo = command == "edit.redo"](Session& s, const CommandResult& end) { if (!end.ok) s.note_unmoved(redo, end.error); });
        return;
    }
    if (const EditorCommand* c = find_editor_command(session_, command); c != nullptr)
        if (const std::string why = command_refusal(session_, *c); !why.empty()) { session_.log(core::Severity::Warning, "editor", std::string(c->title) + ": " + why); return; }
    switch (ask->kind) {
        case AskKind::ModelFile: import_model_dialog(session_); return;
        case AskKind::Files: if (ask->command == "textureset.import") texture_set_dialog(session_); else import_files_dialog(session_); return;
        case AskKind::Folder: {
            platform::FileDialogDesc desc;
            desc.title = ask->hint;
            desc.parent = host_.windows().empty() ? 0 : host_.main_window().window;
            ask_files(session_, platform::FileDialogKind::Folder, desc, [run = std::string(command), param = std::string(ask->param)](Session& to, const std::vector<std::string>& chosen) {
                (void)to.run(run, Value(core::json::Object{{param, Value(chosen.front())}}));
            });
            return;
        }
        case AskKind::Text:
        case AskKind::List: {
            Value state{core::json::Object{}};
            state.set("command", Value(std::string(command)));
            state.set("params", params);
            if (command == "entity.rename" || command == "prefab.create")
                if (const OpenDocument* d = session_.active(); d != nullptr)
                    if (const scene::Entity* e = d->doc->find(session_.primary())) state.set("query", Value(e->name));
            open_overlay("picker", std::move(state));
            return;
        }
    }
}

void EditorApp::open_overlay(std::string_view id, Value state) {
    Panel* p = panel(id);
    if (p == nullptr || host_.windows().empty()) return;
    close_overlay();
    overlay_ = std::string(id);
    p->state = std::move(state);
    p->choose = [this](std::string_view command, const Value& params) { choice_ = std::make_unique<Choice>(Choice{std::string(command), params}); };
    ui::HostWindow& w = host_.main_window();
    w.dirty = true;
    if (rebuild_) return;
    build_overlay(w.doc->root());
    (void)w.doc->update();
    focus_overlay();
}

void EditorApp::close_overlay() {
    if (overlay_.empty()) return;
    if (std::exchange(overlay_, std::string()) == "files") file_list_closed(session_);
    if (host_.windows().empty()) return;
    ui::HostWindow& w = host_.main_window();
    w.dirty = true;
    if (ui::Element* layer = w.doc->root().find("overlay")) { w.doc->release(layer); (void)w.doc->root().remove(layer); }
}

// The palette or the picker, centred over a layout it does not move; a press beside it closes it.
void EditorApp::build_overlay(ui::Element& root) {
    Panel* p = overlay_.empty() ? nullptr : panel(overlay_);
    if (p == nullptr) return;
    ui::Element& layer = add_child(root, "VisualElement", "overlay", "jage-overlay");
    layer.set_picking(true);
    ui::Element& box = add_child(layer, "VisualElement", "panel-" + overlay_, "jage-overlay__box");
    box.set_picking(true);
    // seen on the way down: on_pointer would take the press from the field and the rows
    layer.on_pointer_trickle = [this](ui::Element& e, ui::PointerEventRef& ev) {
        const ui::Element* inside = e.child(0);
        if (ev.kind == "down" && inside != nullptr && !inside->box().world.contains(ev.x, ev.y)) choice_ = std::make_unique<Choice>();
    };
    p->build(session_, box);
    p->built_version = session_.version();
    p->dirty = false;
}

void EditorApp::focus_overlay() {
    if (overlay_.empty()) return;
    ui::Document& doc = *host_.main_window().doc;
    if (overlay_ == "about") { doc.focus(doc.root().find("about-copy")); return; }
    std::string_view name = overlay_ == "palette" ? "palette-search" : "picker-field";
    if (overlay_ == "files") {
        if (doc.focused() != nullptr && std::string_view(doc.focused()->name()).starts_with("files-")) return;
        name = doc.root().find("files-name") != nullptr ? "files-name" : "files-path";
    }
    if (ui::Element* field = doc.root().find(name)) {
        doc.focus(field);
        std::size_t units = 0;
        for (const char c : field->text()) if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) ++units;
        field->set_selection(units, 0);
    }
}

namespace {
// a step's anchor: an element of that name, else a panel's content or its tab
ui::Element* tour_anchor(ui::Element& root, const std::string& anchor) {
    if (anchor.empty()) return nullptr;
    for (const std::string& name : {anchor, "panel-" + anchor, "tab-" + anchor})
        if (ui::Element* e = root.find(name)) return e;
    return nullptr;
}
std::string points(float v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1fpx", static_cast<double>(v));
    return buf;
}
}  // namespace

// A coach mark blocks nothing: the editor works under it, and the outline lets every click through.
void EditorApp::build_tour(ui::Element& root) {
    if (!session_.has_project()) return;
    const TourView v = tour_observe(session_);
    if (!v.active || !v.this_session) return;
    ui::Element& outline = add_child(root, "VisualElement", "tour-outline", "jage-tour-outline");
    outline.set_picking(false);
    outline.set_attribute("anchor", v.current.anchor);
    ui::Element& coach = add_child(root, "VisualElement", "tour-coach", "jage-tour");
    add_child(coach, "Label", "tour-title", "jage-tour__title", v.current.title);
    add_child(coach, "Label", "tour-text", "jage-tour__text", v.current.text);
    ui::Element& bar = add_child(coach, "VisualElement", "", "jage-tour__bar");
    add_child(bar, "Label", "tour-count", "jage-tour__count", std::to_string(v.step) + " of " + std::to_string(v.count));
    ui::Element& skip = add_child(bar, "Button", "tour-skip", "", "Skip the tour");
    skip.on_click = [this](ui::Element&) { (void)session_.run("tour.skip"); };
    ui::Element& back = add_child(bar, "Button", "tour-back", "", "Back");
    back.set_enabled(v.step > 1);
    back.on_click = [this](ui::Element&) { (void)session_.run("tour.back"); };
    ui::Element& next = add_child(bar, "Button", "tour-next", "", v.step >= v.count ? "Done" : "Next");
    next.on_click = [this](ui::Element&) { (void)session_.run("tour.next"); };
}

void EditorApp::place_tour(ui::HostWindow& w) {
    ui::Element& root = w.doc->root();
    ui::Element* coach = root.find("tour-coach");
    ui::Element* outline = root.find("tour-outline");
    if (coach == nullptr || outline == nullptr) return;
    constexpr float kGap = 8, kMargin = 8, kRing = 3;
    const float width = static_cast<float>(w.points_width()), height = static_cast<float>(w.points_height());
    const ui::Rect c = coach->box().world;
    float x = (width - c.width) / 2, y = kMargin * 6;
    if (const ui::Element* anchor = tour_anchor(root, outline->attribute("anchor"))) {
        const ui::Rect r = anchor->box().world;
        outline->set_inline_property("display", "flex");
        outline->set_inline_property("left", points(r.x - kRing));
        outline->set_inline_property("top", points(r.y - kRing));
        outline->set_inline_property("width", points(r.width + 2 * kRing));
        outline->set_inline_property("height", points(r.height + 2 * kRing));
        x = r.x;
        y = r.y + r.height + kGap;
        if (y + c.height > height - kMargin) y = r.y - c.height - kGap;
        if (y < kMargin) y = r.y + kGap;
    } else outline->set_inline_property("display", "none");
    x = std::clamp(x, kMargin, std::max(kMargin, width - c.width - kMargin));
    y = std::clamp(y, kMargin, std::max(kMargin, height - c.height - kMargin));
    coach->set_inline_property("left", points(x));
    coach->set_inline_property("top", points(y));
    (void)w.doc->update();
}

std::string EditorApp::window_title() {
    if (!session_.has_project()) return std::string(core::kProductName);
    const OpenDocument* d = session_.active();
    return (d != nullptr ? d->name + (session_.has_unsaved_changes(d->name) ? "* - " : " - ") : std::string()) + session_.project()->title() + " - " + std::string(core::kProductName) + (session_.playing() ? " (Play mode)" : "");
}

std::string EditorApp::title_text() {
    if (!session_.has_project()) return std::string(core::kProductName);
    std::string t = session_.project()->title();
    if (const OpenDocument* d = session_.active()) t += " / " + d->name + (session_.has_unsaved_changes(d->name) ? " *" : "");
    return t;
}

namespace {
ui::Element& command_icon(Session& s, ui::Element& parent, std::string_view name, Icon icon, std::string_view command, std::string_view classes = {}) {
    ui::Element& b = add_icon_button(parent, name, icon, command_tooltip(command), classes);
    const std::string c(command);
    b.on_click = [&s, c](ui::Element&) { (void)s.run(c); };
    return b;
}
}  // namespace

// Left and right take equal shares, so the play group sits at the window's centre whatever the sides hold.
void EditorApp::build_toolbar(ui::Element& bar) {
    if (!host_.windows().empty()) host_.main_window().doc->release(&bar);
    bar.clear_children();
    ui::Element& left = add_child(bar, "VisualElement", "toolbar-left", "jage-appbar__side");
    ui::Element& history = add_child(left, "VisualElement", "", "jage-segment");
    command_icon(session_, history, "toolbar-undo", Icon::Undo, "edit.undo", "jage-seg").on_click = [this](ui::Element&) { invoke("edit.undo", Value(core::json::Object{})); };
    command_icon(session_, history, "toolbar-redo", Icon::Redo, "edit.redo", "jage-seg").on_click = [this](ui::Element&) { invoke("edit.redo", Value(core::json::Object{})); };
    (void)command_icon(session_, history, "toolbar-save", Icon::Save, "scene.save", "jage-seg");
    segment_ends(history);
    // the open scenes and the project's others, as File > Open Scene lists them
    ui::Element& scenes = add_child(left, "Button", "toolbar-scene", session_.playing() ? "jage-appbar__scene jage-appbar__scene--play" : "jage-appbar__scene", title_text());
    scenes.set_attribute("tooltip", session_.playing() ? "Play mode: changes are lost on Stop, except values kept in the Inspector" : "Open scenes");
    scenes.set_enabled(session_.has_project());
    scenes.on_click = [this](ui::Element& e) { if (e.document() != nullptr) e.document()->menu().open(e.box().world, rows_of("File/Open Scene")); };
    scenes.on_paint = [](ui::Element& e, ui::DrawList& out, const ui::Rect& r) {
        const ui::ComputedStyle& style = e.style();
        const float right = r.x + r.width + style.padding[1];
        draw_icon(out, Icon::ChevronDown, ui::Rect{right - style.padding[1], r.y, style.padding[1], r.height}, style.color, style.font_size);
    };
    ui::Element& centre = add_child(bar, "VisualElement", "toolbar-center", "jage-segment jage-appbar__center");
    const bool playing = session_.playing(), waiting = session_.play_build() == 0 && (session_.play_starting() || (!playing && (session_.play_ready() || session_.play_waits())));
    ui::Element& toggle = command_icon(session_, centre, "play-toggle", Icon::Play, playing || waiting ? "play.stop" : "play.start", playing || waiting ? "jage-icon-btn--lg jage-seg jage-seg--playing" : "jage-icon-btn--lg jage-seg");
    toggle.set_enabled(playing || session_.play_build() == 0);  // the running compile's row below holds Cancel
    ui::Element& from_view = command_icon(session_, centre, "play-from-view", Icon::PlayFromView, "play.from_view", "jage-icon-btn--lg jage-seg");
    from_view.set_enabled(!playing && !waiting && session_.play_build() == 0);
    ui::Element& pause = command_icon(session_, centre, "play-pause", Icon::Pause, "play.pause", playing && session_.paused() ? "jage-icon-btn--lg jage-seg jage-seg--on" : "jage-icon-btn--lg jage-seg");
    ui::Element& step = command_icon(session_, centre, "play-step", Icon::Step, "play.step", "jage-icon-btn--lg jage-seg");
    pause.set_enabled(session_.playing());
    step.set_enabled(session_.playing());
    segment_ends(centre);
    ui::Element& right = add_child(bar, "VisualElement", "toolbar-right", "jage-appbar__side jage-appbar__side--end");
    if (const std::uint64_t compiling = session_.play_build(); compiling != 0) {
        add_child(right, "Label", "play-compiling", "jage-dim", "Compiling C# for Play");
        ui::Element& cancel = add_child(right, "Button", "play-compiling-cancel", "", "Cancel");
        cancel.on_click = [this, compiling](ui::Element&) { (void)session_.run("operation.cancel", core::json::Value(core::json::Object{{"id", core::json::Value(compiling)}})); };
    }
    if (waiting) {
        add_child(right, "Label", "play-starting", "jage-dim", play_wait_text());
        if (session_.play_start_is_stuck()) add_child(right, "Button", "play-start-anyway", "", "Start anyway").on_click = [this](ui::Element&) { (void)session_.run("play.start_anyway"); };
        if (session_.play_start_cancels()) add_child(right, "Button", "play-starting-cancel", "", "Cancel").on_click = [this](ui::Element&) { (void)session_.cancel_play_start(); };
    }
    ui::Element& palette = add_child(right, "Button", "toolbar-palette", "", "Commands");
    palette.set_attribute("tooltip", "Command Palette (" + std::string(panel_info("palette")->shortcut) + ")");
    palette.on_click = [this](ui::Element&) { (void)show_panel("palette"); };
    (void)command_icon(session_, right, "toolbar-layout", Icon::Layout, "window.reset-layout");
}

std::string EditorApp::play_wait_text() const {
    if (session_.play_starting()) return session_.play_note();
    std::size_t done = 0, total = 0;
    if (!scene_view(session_).preparing(done, total)) return "Play starts";
    return "Play starts: " + std::string(Session::kShaders) + ", " + std::to_string(done) + " of " + std::to_string(total);
}

bool EditorApp::refresh_panels(ui::HostWindow& w, float dt) {
    JAGE_PROFILE_ZONE("editor.panels", "editor");
    bool rebuilt = false;
    for (auto& [id, p] : panels_) {
        ui::Element* content = this->content(w, id);
        if (content == nullptr) continue;
        p->tick(session_, *content, dt);
        if (!p->dirty && !p->shows_values() && p->built_version >= session_.version_beyond_values()) p->built_version = session_.version();
        if ((p->dirty || p->built_version != session_.version()) && !p->holds_pointer(session_)) {
            if (!p->dirty && p->follow(session_, *content)) {
                p->built_version = session_.version();
                rebuilt = true;
                continue;
            }
            // what a person holds in the panel goes over to its new elements: focus and caret, scroll offsets, a held button
            w.doc->rebuild(*content, [&](ui::Element& into) { p->build(session_, into); });
            p->built_version = session_.version();
            p->dirty = false;
            p->restored(session_, *content);
            rebuilt = true;
        }
    }
    return rebuilt;
}

void EditorApp::prune_material_previews() {
    if (images_ == nullptr) return;
    std::set<std::string, std::less<>> sources;
    for (const auto& w : host_.windows())
        for (const auto& [id, p] : panels_) {
            ui::Element* c = content(*w, id);
            if (c == nullptr) continue;
            c->visit([&](ui::Element& el) {
                if (el.type() != "Image") return;
                const std::string src = el.attribute("src");
                if (const std::size_t colon = src.find(':'); colon != std::string::npos) {
                    const auto scheme = std::string_view(src).substr(0, colon);
                    if (image_source_registry.find(scheme) || view_source_registry.find(scheme)) sources.insert(src);
                }
            });
        }
    images_->views().retain(sources, host_.renderer());
    images_->retain_registered_sources(sources, host_.renderer() != nullptr ? &host_.renderer()->textures() : nullptr);
    std::set<std::uint64_t> active;
    for (const auto& w : host_.windows()) {
        ui::Element* insp = content(*w, "inspector");
        if (insp == nullptr) continue;
        insp->visit([&](ui::Element& el) {
            if (el.type() != "Image") return;
            const std::string src = el.attribute("src");
            if (const std::uint64_t key = material_preview_key(src); key != 0) active.insert(key);
        });
    }
    images_->retain_material_previews(active, host_.renderer() != nullptr ? &host_.renderer()->textures() : nullptr);
}

void EditorApp::sync_schema_panels() {
    if (!schema::in_frame()) (void)schema::apply_pending_registrations();
    const std::uint64_t rev = schema::registration_revision();
    if (rev == framed_schema_) return;
    framed_schema_ = rev;
    for (const auto& w : host_.windows()) {
        if (w->doc == nullptr) continue;
        if (refresh_panels(*w, 0.0f)) w->dirty = true;
    }
}

bool EditorApp::show_panel(std::string_view id) {
    if (editor_code(session_).show_corner(session_, id, true)) return true;
    const PanelInfo* info = panel_info(id, &session_);
    if (info == nullptr) return false;
    if (info->overlay) return show_palette({});
    if (!layout_.contains(id) && id == "preferences" && layout_.contains("viewport")) {
        (void)layout_.dock(id, "viewport", DockEdge::Center);
        (void)layout_.activate(id);
    } else if (!layout_.reopen(id)) {
        return false;
    }
    pressed_panel_ = id;
    session_.layout = layout_.to_json();
    rebuild_ = true;
    return true;
}

bool EditorApp::show_palette(std::string_view query) {
    open_overlay("palette", Value(core::json::Object{{"query", Value(std::string(query))}}));
    return !overlay_.empty();
}

bool EditorApp::undock_panel_at(std::string_view id, float x, float y, float width, float height) {
    std::string disp;
    if (!host_.windows().empty()) disp = host_.main_window().display;
    if (!layout_.undock(id, x, y, width, height, disp)) return false;
    if (!headless_ && !layout_.floating().empty()) place_floating_on_displays(layout_.floating().back(), platform::displays());
    session_.layout = layout_.to_json();
    rebuild_ = true;
    return true;
}

bool EditorApp::undock_panel(std::string_view id) {
    const float offset = static_cast<float>(layout_.floating().size()) * 28.0f;
    const float base_x = !host_.windows().empty() && host_.main_window().positioned ? static_cast<float>(host_.main_window().x) + 120.0f : 120.0f;
    const float base_y = !host_.windows().empty() && host_.main_window().positioned ? static_cast<float>(host_.main_window().y) + 120.0f : 120.0f;
    return undock_panel_at(id, base_x + offset, base_y + offset, 480.0f, 360.0f);
}

bool EditorApp::dock_floating(std::size_t index, std::string_view target, DockEdge edge) {
    const bool ok = layout_.redock_floating(index, target, edge);
    if (ok) { session_.layout = layout_.to_json(); rebuild_ = true; }
    return ok;
}

bool EditorApp::maximise_panel(std::string_view id) {
    if (!layout_.maximise(id)) return false;
    session_.layout = layout_.to_json();
    rebuild_ = true;
    return true;
}

void EditorApp::capture_floating_geometry() {
    bool changed = false;
    const auto& windows = host_.windows();
    for (std::size_t wi = 1; wi < windows.size(); ++wi) {
        ui::HostWindow& w = *windows[wi];
        FloatingGroup* const group = floating_group(w.tag);
        if (group == nullptr) continue;
        FloatingGroup& f = *group;
        if (w.window != 0) {
            if (platform::WindowState st; platform::window_state(w.window, st)) {
                w.x = st.x; w.y = st.y; w.display = st.display; w.positioned = true;
            }
        }
        const float pw = static_cast<float>(w.points_width());
        const float ph = static_cast<float>(w.points_height());
        if (w.positioned && (std::fabs(f.x - static_cast<float>(w.x)) > 0.5f || std::fabs(f.y - static_cast<float>(w.y)) > 0.5f)) {
            f.x = static_cast<float>(w.x);
            f.y = static_cast<float>(w.y);
            changed = true;
        }
        if (pw >= 64.0f && ph >= 64.0f && (std::fabs(f.width - pw) > 0.5f || std::fabs(f.height - ph) > 0.5f)) {
            f.width = pw;
            f.height = ph;
            changed = true;
        }
        if (!w.display.empty() && f.display != w.display) {
            f.display = w.display;
            changed = true;
        }
    }
    if (changed) session_.layout = layout_.to_json();
}

FloatingGroup* EditorApp::floating_group(std::size_t number) {
    for (FloatingGroup& f : layout_.floating())
        if (f.window == number) return &f;
    return nullptr;
}

void EditorApp::close_floating_windows() {
    while (host_.windows().size() > 1) {
        contents_.erase(host_.windows().back().get());
        host_.close_window(host_.windows().size() - 1);
    }
}

void EditorApp::sync_floating_windows() {
    // one OS window per floating group; closed windows re-dock their panels
    capture_floating_geometry();
    const auto& windows = host_.windows();
    const std::vector<platform::DisplayInfo> screens = headless_ ? std::vector<platform::DisplayInfo>{} : platform::displays();
    for (std::size_t i = 0; i < layout_.floating().size(); ++i) {
        bool have = false;
        for (const auto& w : windows) if (w->tag == layout_.floating()[i].window) have = true;
        if (have) continue;
        FloatingGroup& f = layout_.floating()[i];
        place_floating_on_displays(f, screens);
        std::string title(core::kProductName);
        if (f.root->leaf() && !f.root->tabs.empty()) if (const PanelInfo* info = panel_info(f.root->tabs[0], &session_)) title += " - " + std::string(info->title);
        ui::HostWindow& hw = host_.open_window(title, static_cast<std::uint32_t>(f.width), static_cast<std::uint32_t>(f.height),
                                               true, core::saturate_cast<std::int32_t>(std::round(f.x)), core::saturate_cast<std::int32_t>(std::round(f.y)));
        hw.tag = f.window;
        if (hw.display.empty()) hw.display = f.display;
        else f.display = hw.display;
    }
    for (std::size_t wi = 1; wi < windows.size();) {
        ui::HostWindow& w = *windows[wi];
        const FloatingGroup* const group = floating_group(w.tag);
        if (w.closed || group == nullptr) {
            if (w.closed && group != nullptr) {
                std::vector<std::string> tabs;
                std::function<void(const DockNode&)> collect = [&](const DockNode& n) {
                    if (n.leaf()) tabs.insert(tabs.end(), n.tabs.begin(), n.tabs.end());
                    else { collect(*n.first); collect(*n.second); }
                };
                collect(*group->root);
                layout_.floating().erase(layout_.floating().begin() + (group - layout_.floating().data()));
                for (const std::string& t : tabs) (void)layout_.reopen(t);
                session_.layout = layout_.to_json();
            }
            contents_.erase(&w);
            host_.close_window(wi);
            rebuild_ = true;
            continue;
        }
        ++wi;
    }
}

void EditorApp::open_device_frame(void* user) {
    auto* app = static_cast<EditorApp*>(user);
    const auto lock = scripting::bindings::lock_services();
    if (app->frame_open_ || app->host_.device() == nullptr) return;
    app->host_.device()->begin_frame();
    app->frame_open_ = true;
}

void EditorApp::end_device_frame(void* user) {
    auto* app = static_cast<EditorApp*>(user);
    const auto lock = scripting::bindings::lock_services();
    if (!app->frame_open_) return;
    app->host_.device()->end_frame();
    app->frame_open_ = false;
}

// Seen on the screen in the application in front: what lets the Scene view's clock run.
bool EditorApp::scene_in_front() const {
    bool active = false, seen = false;
    for (const auto& w : host_.windows()) {
        platform::WindowState state;
        if (w->doc == nullptr || !platform::window_state(w->window, state)) continue;
        active = active || state.app_active;
        seen = seen || (state.visible && !state.occluded && content(*w, "viewport") != nullptr);
    }
    return active && seen;
}

// The Game tab is shown while it is the active tab of its group, docked or floating; its window's scale is the target's in Free.
void EditorApp::sync_game_view() {
    GameView& game = game_view(session_);
    game.apply_gate();
    if (!layout_.contains("game")) {
        game.set_visible(false);
        if (!game.streams() && !sequence_preview(session_).waiting && session_.window_request != "show:game") game.release();
        return;
    }
    const DockNode* group = layout_.find_panel("game");
    game.set_visible(group != nullptr && group->active < group->tabs.size() && group->tabs[group->active] == "game");
    // the window that holds the tab, searched again only when the one found last no longer holds it
    const ui::HostWindow* found = nullptr;
    for (const auto& w : host_.windows()) if (w->window == game_window_ && w->doc != nullptr && w.get() == game_host_window_ && content(*w, "game") != nullptr) found = w.get();
    if (found == nullptr)
        for (const auto& w : host_.windows()) if (w->doc != nullptr && content(*w, "game") != nullptr) found = w.get();
    if (found == nullptr && !host_.windows().empty()) found = &host_.main_window();
    game_host_window_ = found;
    game_window_ = found != nullptr ? found->window : 0;
    game.set_window(game_window_, found != nullptr ? found->dpi : 1.0f);
}

// A panel keeps the keys while no element has the focus, which a shortcut of everywhere takes away, and its group's tab in front has them after it.
void EditorApp::follow_keys(ui::HostWindow& w, const platform::Event& e) {
    KeyFocus& keys = key_focus(session_);
    if (e.type == platform::EventType::WindowBlur) keys.held.clear();
    ui::Shortcut key;
    const bool down = e.type == platform::EventType::KeyDown;
    if ((down || e.type == platform::EventType::KeyUp) && ui::shortcut_of(e, key)) {
        if (!down) { if (keys.held == key.key) keys.held.clear(); }
        else if (!key.ctrl) keys.held = key.key;  // a command's key is held for no mouse button
    }
    if (e.type == platform::EventType::MouseDown) {
        if (std::string under = panel_under_point(w, e.x, e.y); !under.empty()) pressed_panel_ = std::move(under);
    } else if (down) {
        for (const ui::Element* at = w.doc != nullptr ? w.doc->focused() : nullptr; at != nullptr; at = at->parent())
            if (at->name().starts_with("panel-")) { pressed_panel_ = at->name().substr(6); break; }
    } else return;
    std::string panel_id;
    if (layout_.is_maximised()) panel_id = layout_.maximised();
    else if (const DockNode* group = layout_.find_panel(pressed_panel_); group != nullptr && group->active < group->tabs.size()) panel_id = group->tabs[group->active];
    const Panel* shown = panel_id.empty() ? nullptr : panel(panel_id);
    keys.mode = shown != nullptr ? std::string(shown->key_mode(session_)) : std::string();
    keys.panel = std::move(panel_id);
}

bool EditorApp::run_editor_shortcut(const ui::Shortcut& pressed) {
    const KeyFocus at = key_focus(session_);
    const KeyTable& keys = key_table(session_);
    if (keys.holds(at.panel, at.mode, pressed)) return true;  // it waits for a mouse button
    if (const KeyRow* row = keys.pressed(at.panel, at.mode, pressed); row != nullptr && (row->action != "launcher.open" || !launcher_program().empty())) {
        const std::string_view action = row->action;  // the registry's text: a field that ends its typing may change the table
        if (row->place.empty()) host_.main_window().doc->focus(nullptr);
        const std::string_view name = action == "play.start" && (session_.playing() || session_.play_ready() || session_.play_starting() || session_.play_waits()) ? std::string_view("play.stop") : action;  // Play's key toggles, as its button does
        invoke(name, Value(core::json::Object{}));
        return true;
    }
    for (const PanelInfo& p : panel_infos()) { Shortcut s; if (!p.shortcut.empty() && parse_shortcut(p.shortcut, s) && s == pressed) { (void)show_panel(p.id); return true; } }
#ifdef __APPLE__
    // a Mac keyboard's delete key is Backspace: alone or with Cmd it runs what Delete does
    if (pressed.key == "backspace" && !pressed.shift && !pressed.alt) return run_editor_shortcut(ui::Shortcut{false, false, false, "delete"});
#endif
    return false;
}

namespace {
// A fly key while the right button is held (or its release at any time): true when the key belongs to the fly camera.
bool fly_key(FlyKeys& fly, platform::Key key, bool shift, bool down) {
    fly.fast = shift;
    if (!fly.active && down) return false;
    bool* slot = key == platform::Key::W ? &fly.forward : key == platform::Key::S ? &fly.back : key == platform::Key::A ? &fly.left : key == platform::Key::D ? &fly.right
               : key == platform::Key::E ? &fly.up : key == platform::Key::Q ? &fly.down : nullptr;
    if (slot == nullptr) return key == platform::Key::LeftShift || key == platform::Key::RightShift ? fly.active : false;
    *slot = down;
    return fly.active || !down;
}
}  // namespace

// The held fly keys move the camera at the session's fly speed, faster the longer they are held, three times that with shift, in its own frame (Q and E along world up).
void EditorApp::fly_camera(float dt) {
    SceneView& view = scene_view(session_);
    if (!flying(view.fly) || !view.visible()) { view.fly.held = view.fly.rate = 0; return; }
    if (view.fly.held == 0) dt = std::min(dt, 0.1f);  // the key's first frame may carry an idle wait; after it a slow frame flies its whole time
    const UserPreferences& prefs = user_preferences(session_);
    const float mult = view.fly.fast ? prefs.fly_fast_multiplier : 1.0f;
    const float dist = prefs.fly_acceleration ? (flown_metres(view.fly.held + dt) - flown_metres(view.fly.held)) : dt;
    const float step = session_.fly_speed * mult * dist;
    view.fly.held += dt;
    if (dt > 0) view.fly.rate = step / dt;
    const float f = static_cast<float>(view.fly.forward) - static_cast<float>(view.fly.back), r = static_cast<float>(view.fly.right) - static_cast<float>(view.fly.left), u = static_cast<float>(view.fly.up) - static_cast<float>(view.fly.down);
    float rt[3], up[3], fw[3];
    camera_axes(session_.camera, rt, up, fw);
    session_.camera.x += (fw[0] * f + rt[0] * r) * step;
    session_.camera.y += (fw[1] * f + rt[1] * r + u) * step;
    session_.camera.z += (fw[2] * f + rt[2] * r) * step;
    session_.camera_flew();
}

void EditorApp::sync_fly_pointer() {
    const bool want = scene_view(session_).fly.active && (fly_captured_ || !platform::cursor_captured(fly_window_));
    if (want == fly_captured_) return;
    fly_captured_ = want;
    platform::set_cursor_captured(fly_window_, want);
}

// The menu of a right click in the Scene view, where the button went down.
void EditorApp::open_scene_menu() {
    scene_menu_due_ = false;
    for (const auto& w : host_.windows()) {
        if (w->window != right_click_.window || w->doc == nullptr) continue;
        const ui::Element* canvas = w->doc->root().find("viewport-canvas");
        if (canvas == nullptr) return;
        std::vector<ui::MenuItem> items = scene_menu_items(session_, canvas->box().world, right_click_.x, right_click_.y, [this](std::string_view command, const Value& params) { choose(command, params); }, &scene_menu_due_);
        if (scene_menu_due_) return;  // a chunk's document is still read: the frame that has it opens the menu
        w->doc->menu().open_at(right_click_.x, right_click_.y, std::move(items));
        w->dirty = true;
        return;
    }
}

// The Scene view takes a key while its canvas has the focus, or nothing has it and the pointer was last over the canvas.
bool EditorApp::scene_keys(ui::HostWindow* w) {
    const ui::Element* f = w->doc->focused();
    return f != nullptr ? f->name() == "viewport-canvas" : spline_tool_pointer_over(session_);
}

// Keys of the terrain tool's outline: Enter closes the ring, then applies the brush, Backspace takes a corner back, Escape drops the ring, then all;
// of a copy on the gizmo: Enter lays it down, Escape takes a held drag back, then ends it.
bool EditorApp::outline_key(ui::HostWindow* w, const platform::Event& e) {
    TerrainEditing* t = scene_view(session_).terrain_editing();
    const TerrainOutline& o = terrain_brush(session_).outline;
    const bool typing = w->doc->focused() != nullptr && w->doc->focused()->text_field();
    if (session_.tool != "terrain" || t == nullptr || typing) return false;
    const bool enter = e.key == platform::Key::Enter || e.key == platform::Key::KpEnter;
    if (terrain_brush(session_).copy.active) {
        if (enter) { if (const CommandResult r = session_.run("terrain.copy.apply"); !r.ok) session_.note_in_view(r.error); }
        else if (e.key == platform::Key::Escape) t->copy_back();
        else return false;
        return true;
    }
    if (!terrain_brush(session_).region() || o.empty()) return false;
    if (enter) {
        if (o.open.points.empty() || !t->outline_close()) (void)session_.run("terrain.outline.apply");
        return true;
    }
    if (e.key == platform::Key::Backspace) { t->outline_back(); return true; }
    if (e.key != platform::Key::Escape) return false;
    if (o.open.points.empty()) t->outline_clear();
    else t->outline_drop_open();
    return true;
}

// A rebuilt panel can miss the release. Finish its drag before another press in the same frame.
void EditorApp::finish_pending_release() {
    if (!std::exchange(release_pending_, false)) return;
    session_.material_preview_drag.active = false;
    if (TerrainEditing* t = scene_view(session_).terrain_editing(); t != nullptr) t->lose_release();
}

namespace {
// Escape closes an open picker, unless what the keys go to is nearer: a carried object, an open list, another text field.
bool escape_closes_picker(ui::Document& doc, bool repeat) {
    const ui::Element* const field = doc.focused();
    const ui::Element* at = field;
    while (at != nullptr && !at->has_class("jage-picker")) at = at->parent();
    if (doc.drag().active() || doc.has_open_dropdown() || (field != nullptr && field->text_field() && at == nullptr)) return false;
    // a graph's canvas gives a wire, a box or its view back through the document's keys alone
    if (field != nullptr && at == nullptr && doc.captured() == field && doc.offer_key(ui::KeyEvent{ui::Key::Escape, false, false, false, repeat})) return true;
    return close_open_picker(doc.root());
}
}  // namespace

namespace {
// The field of the row that waits for its button: a press anywhere else does what it does there.
bool on_listening_field(ui::Document& doc, const PreferencesUiState& ui, float x, float y) {
    const std::string field = "prefs-key-" + key_id(ui.rebinding_place, ui.rebinding_command);
    for (const ui::Element* at = ui::pick(doc.root(), x, y); at != nullptr; at = at->parent()) if (at->name() == field) return true;
    return false;
}
}  // namespace

// With play focus the game takes the keys and the pointer first; the right button flies: W A S D Q E move the camera, not the tools.
bool EditorApp::host_event(ui::HostWindow* w, const platform::Event& e) {
    if (e.type == platform::EventType::MouseDown || e.type == platform::EventType::KeyDown) ++session_.gesture;
    if (e.type == platform::EventType::KeyboardLayoutChanged) { rebuild_ = true; return false; }  // the shortcuts' labels follow the layout
    if (w != nullptr && !e.contained) follow_keys(*w, e);
    if (e.contained) {  // for the game alone: no menu, field, button or shortcut of the editor sees it
        if (game_view(session_).take_event(e) && w != nullptr) w->dirty = true;
        return true;
    }
    if (w != nullptr && w->doc != nullptr && w->doc->menu().is_open()) return false;  // the open menu's
    if (e.type == platform::EventType::MouseDown && w != nullptr && w->doc != nullptr && preferences_capturing_mouse(session_) && on_listening_field(*w->doc, preferences_ui_state(session_), e.x, e.y)) {
        constexpr std::string_view kButtons[] = {"left mouse", "right mouse", "middle mouse"};
        const platform::MouseButton button = host_.pressed_button(e);
        const std::string_view name = button == platform::MouseButton::Left ? kButtons[0] : button == platform::MouseButton::Right ? kButtons[1] : button == platform::MouseButton::Middle ? kButtons[2] : std::string_view();
        if (name.empty()) return false;
        preferences_take_mouse(session_, ui::Shortcut{e.mods.super || (e.mods.control && button == e.button), e.mods.shift, e.mods.alt, std::string(name), key_focus(session_).held});
        w->dirty = true;
        return true;
    }
    if (e.type == platform::EventType::KeyDown && preferences_capturing_key(session_)) {
        const bool prefs_here = w != nullptr && w->doc != nullptr && w->doc->root().find("panel-preferences") != nullptr;
        const bool typing = w != nullptr && w->doc != nullptr && w->doc->focused() != nullptr && w->doc->focused()->text_field();
        if (prefs_here && !typing && overlay_.empty()) { w->dirty = true; return preferences_handle_key(session_, e); }
        if (typing || !overlay_.empty() || !layout_.contains("preferences")) {
            PreferencesUiState& ui = preferences_ui_state(session_);
            ui.rebinding_command.clear();
            ui.key_filter_listening = false;
            session_.touch("tool");
        }
    }
    if (w != nullptr && !overlay_.empty() && w == &host_.main_window()) {
        if (e.type != platform::EventType::KeyDown) return false;
        w->dirty = true;
        Panel* p = panel(overlay_);
        const bool taken = p != nullptr && p->key(session_, e.key);
        if (taken || e.key != platform::Key::Escape) return taken;
        close_overlay();
        return true;
    }
    if (game_view(session_).take_event(e)) { if (w != nullptr) w->dirty = true; return true; }
    if (w == nullptr) return false;
    switch (e.type) {
        case platform::EventType::WindowFocus:
            check_disk_ = true;
            came_back_ = came_back_ || (platform::message_box_closed_ns() == box_seen_ && platform::monotonic_ns() >= box_until_);
            return false;
        case platform::EventType::WindowBlur:
            scene_view(session_).fly = FlyKeys{};
            scene_view(session_).pan_2d = false;
            // the mouse's release goes to another window, so its drag ends with what it painted; a pen's goes on to its lift
            if (TerrainEditing* t = scene_view(session_).terrain_editing(); t != nullptr && !host_.pen_presses()) t->lose_release();
            scene_view(session_).vertex_snap = false;
            return false;
        case platform::EventType::MouseDown:
            if (e.button == platform::MouseButton::Left) finish_pending_release();
            if (!scene_view(session_).fly.active && !scene_view(session_).pan_2d) { fly_window_ = e.window; fly_button_ = e.button; }
            scene_menu_due_ = false;
            right_click_ = RightClick{e.window, e.button, e.x, e.y, 0, 0, 0, !scene_view(session_).fly.active && !scene_view(session_).pan_2d && !platform::cursor_captured(e.window)};
            return false;
        // the fly ends with its button, also when a rebuilt panel no longer holds the element the press went to
        case platform::EventType::MouseUp:
            // the canvas took the press as its look around, and it stayed a click
            if (right_click_.open && e.button == right_click_.button && scene_view(session_).fly.menu_press) scene_menu_due_ = true;
            right_click_.open = false;
            if (e.button == fly_button_) { scene_view(session_).fly = FlyKeys{}; scene_view(session_).pan_2d = false; }
            if (e.button == platform::MouseButton::Left) release_pending_ = true;
            return false;
        case platform::EventType::WindowMoved:
        case platform::EventType::WindowResize:
            if (FloatingGroup* const group = floating_group(w->tag)) {
                FloatingGroup& f = *group;
                if (e.type == platform::EventType::WindowMoved) {
                    if (platform::WindowState st; w->window != 0 && platform::window_state(w->window, st)) {
                        f.x = static_cast<float>(st.x); f.y = static_cast<float>(st.y); f.display = st.display;
                    } else {
                        f.x = e.x; f.y = e.y;
                    }
                } else {
                    const float sc = e.dpi_scale > 0 ? e.dpi_scale : w->dpi;
                    f.width = std::max(240.0f, static_cast<float>(e.width) / std::max(0.5f, sc));
                    f.height = std::max(180.0f, static_cast<float>(e.height) / std::max(0.5f, sc));
                }
                session_.layout = layout_.to_json();
            }
            return false;
        case platform::EventType::MouseMove:
            if (right_click_.open && e.window == right_click_.window) {
                const bool motion = fly_captured_ && e.window == fly_window_;  // a captured pointer sends its way, not its place
                right_click_.dx = motion ? right_click_.dx + e.x : e.x - right_click_.x;
                right_click_.dy = motion ? right_click_.dy + e.y : e.y - right_click_.y;
                if (std::fabs(right_click_.dx) + std::fabs(right_click_.dy) > kClickPoints) right_click_.open = false;
            }
            if (!fly_captured_ || e.window != fly_window_) {
                if (const std::string hp = panel_under_point(*w, e.x, e.y); !hp.empty()) hovered_panel_ = hp;
                return false;
            }
            if (scene_view(session_).fly.active) (void)session_.run("view.fly", Value(core::json::Object{{"yaw", Value(static_cast<double>(e.x) * 0.005)}, {"pitch", Value(static_cast<double>(-e.y) * 0.005)}}));
            w->dirty = true;
            return true;
        case platform::EventType::MouseScroll:
            if (!scene_view(session_).fly.active) return false;
            right_click_.open = false;
            session_.fly_speed = fly_speed_after(session_.fly_speed, std::clamp(e.y, -1.0f, 1.0f));  // a trackpad's fine steps are parts of a notch
            session_.fly_speed_set = session_.fly_hint_done = true;
            w->dirty = true;
            return true;
        case platform::EventType::KeyUp: w->dirty = true; if (platform::shortcut_key(e) == platform::Key::V) scene_view(session_).vertex_snap = false; (void)fly_key(scene_view(session_).fly, e.key, e.mods.shift, false); return true;
        case platform::EventType::KeyDown:
            if (starts_empty() && w->doc != nullptr && start_.key(*w->doc, e)) { w->dirty = true; return true; }
            // while a hand holds something, what takes Escape back from it comes before the picker
            if (e.key == platform::Key::Escape && w->doc != nullptr && drag_tab_.empty() && !scene_view(session_).drag_held && w->doc->captured() == nullptr && escape_closes_picker(*w->doc, e.repeat)) { w->dirty = true; return true; }
            if (e.key == platform::Key::Escape && !drag_tab_.empty()) { clear_tab_drag_preview(); w->dirty = true; return true; }
            if (w->doc != nullptr && viewport_annotate_key(session_, *w->doc, e)) { w->dirty = true; return true; }
            if (ui::Element* canvas = e.key == platform::Key::Escape && scene_view(session_).drag_held && w->doc != nullptr ? w->doc->root().find("viewport-canvas") : nullptr; canvas != nullptr && canvas->on_pointer) {
                canvas->on_pointer(*canvas, ui::PointerEventRef{"escape", 0, 0, 0, 0, 0, false, false, false, 0});
                w->dirty = true;
                return true;
            }
            if (TerrainEditing* t = scene_view(session_).terrain_editing(); e.key == platform::Key::Escape && t != nullptr && t->dragging()) { t->cancel(); w->dirty = true; return true; }
            if (outline_key(w, e)) { w->dirty = true; return true; }
            if (e.key == platform::Key::Escape && w->doc != nullptr && (w->doc->focused() == nullptr || !w->doc->focused()->text_field()) && session_.cancel_play_start()) { w->dirty = true; return true; }
            // the spline tool's keys act on its selected points before the shortcuts act on the entity
            if (session_.tool == "spline" && !e.mods.control && (!e.mods.super || e.key == platform::Key::Backspace) && !e.mods.alt && scene_keys(w) && spline_tool_key(session_, e.key)) { w->dirty = true; return true; }
            if (!e.mods.control && (!e.mods.super || e.key == platform::Key::Backspace) && !e.mods.alt && scene_keys(w) && scene_tools(session_).key(e.key)) { w->dirty = true; return true; }
            if (!e.mods.control && (!e.mods.super || e.key == platform::Key::Backspace) && !e.mods.alt && scene_keys(w) && view_tools(session_).key(e.key, e.mods.shift)) { w->dirty = true; return true; }
            if (!e.mods.control && !e.mods.super && !e.mods.alt && scene_keys(w) && object_brush(session_).key(e.key, e.mods.shift)) { w->dirty = true; return true; }
            if (!e.mods.alt &&
                (w->doc == nullptr || w->doc->focused() == nullptr || !w->doc->focused()->text_field()) &&
                (hovered_panel_ == "tile_palette" ||
                 (session_.camera.mode_2d && (session_.tool == kTileTool || layout_.contains("tile_palette")) &&
                  (scene_keys(w) || (w->doc != nullptr && w->doc->focused() == nullptr)))) &&
                tile_palette(session_).key(e.key, e.mods.shift, e.mods.super || e.mods.control)) {
                w->dirty = true;
                return true;
            }
            if (session_.camera.mode_2d && !session_.playing() && !session_.selection().empty() && !e.mods.control && !e.mods.super && !e.mods.alt &&
                (w->doc == nullptr || w->doc->focused() == nullptr || !w->doc->focused()->text_field()) &&
                (scene_keys(w) || (w->doc != nullptr && w->doc->focused() == nullptr)) &&
                (e.key == platform::Key::Left || e.key == platform::Key::Right || e.key == platform::Key::Up || e.key == platform::Key::Down)) {
                double step = 1.0 / static_cast<double>(scene_2d_camera_info(session_).ppu);
                if (e.mods.shift) {
                    float org[2] = {0.0f, 0.0f};
                    float cs = 1.0f;
                    (void)active_tile_layer_grid(session_, org, cs, false);
                    step = static_cast<double>(cs);
                }
                const double dx = e.key == platform::Key::Right ? step : (e.key == platform::Key::Left ? -step : 0.0);
                const double dy = e.key == platform::Key::Up ? step : (e.key == platform::Key::Down ? -step : 0.0);
                (void)session_.run("transform.move", Value(core::json::Object{{"x", Value(dx)}, {"y", Value(dy)}, {"z", Value(0.0)}, {"space", Value("global")}}));
                w->dirty = true;
                return true;
            }
            if (e.key == platform::Key::Escape && w->doc != nullptr && escape_closes_picker(*w->doc, e.repeat)) { w->dirty = true; return true; }
            if (platform::shortcut_key(e) == platform::Key::V && !e.mods.control && !e.mods.super && !e.mods.alt && !scene_view(session_).fly.active && (w->doc->focused() == nullptr || !w->doc->focused()->text_field())) {
                scene_view(session_).vertex_snap = true;
                w->dirty = true;
                return true;
            }
            if (!fly_key(scene_view(session_).fly, e.key, e.mods.shift, true)) return false;
            right_click_.open = false;
            w->dirty = true;
            return true;
        default: return false;
    }
}

const std::string& EditorApp::device_lost() {
    if (host_.device() != nullptr && device_lost_.empty()) device_lost_ = host_.device()->lost_reason();
    return device_lost_;
}

namespace {
void count_view_memory(Session& s) {
    if (renderer::Renderer* r = scene_view(s).renderer(); r != nullptr) r->count_memory();
    if (player::Host* host = game_view(s).host(); host != nullptr && host->renderer() != nullptr) host->renderer()->count_memory();
}

void record_memory_areas(core::Nanoseconds now) {
    JAGE_PROFILE_ZONE("editor.profile.areas", "editor");
    const auto report = core::profile_memory_report();
    const char* total = report.footprint ? "Process footprint" : report.heap_source == core::kNamedHeap ? "Named pools and device" : "Engine owned";
    core::profile_point(core::TraceKind::Memory, total, "Total", static_cast<std::int64_t>(profile_memory_total(report)), now, now);
    for (const auto& [area, bytes] : profile_memory_areas(report)) core::profile_point(core::TraceKind::Memory, area, "Pool", static_cast<std::int64_t>(bytes), now, now);
}

void sample_profile_memory(Session& s, bool force) {
    if (!core::profile_stream_active()) return;
    static thread_local core::Nanoseconds next = 0;
    const auto now = core::now();
    if (!force && now < next) return;
    next = now + 500'000'000;
    JAGE_PROFILE_ZONE("editor.profile.memory", "editor");
    count_view_memory(s);
    platform::request_memory_sample(force ? platform::MemorySample::FirstPicture : platform::MemorySample::Areas, now, record_memory_areas);
}
}  // namespace

core::MemoryReport editor_memory_report(Session& s) {
    count_view_memory(s);
    return core::memory_report();
}

bool EditorApp::frame(float dt) {
    JAGE_PROFILE_ZONE("editor.frame", "editor");
    const core::FrameThread frames("the editor's frame");
    core::profile_point(core::TraceKind::Heartbeat, "Drawing", "Window");
    sample_profile_memory(session_, false);
    // before the loading jobs, which take every core while a world opens
    if (!raised_ && session_.in_window()) {
        raised_ = true;
        if (!platform::set_current_thread_priority(platform::ThreadPriority::High))
            session_.log(core::Severity::Info, "editor", "the editor's frames keep their thread's priority: the system refused High");
    }
    const core::BlockingLoad batch(core::BlockingLoad::Why::HeadlessCommand, platform::batch_mode());
    core::mark_frame();
    budget_.begin_frame();
    session_.frame_budget = !headless_ && session_.in_window() ? &budget_ : nullptr;
    // no new device: play mode ends and the session ends as at a logoff, then the editor ends
    const auto end_for_lost_device = [this] {
        session_.log(core::Severity::Error, "editor", "the graphics device was lost: " + device_lost_);
        game_view(session_).release();  // its host goes before the device it draws on
        session_.end_session();
        return false;
    };
    if (!device_lost().empty() && !renew_device()) return end_for_lost_device();
    sync_schema_panels();
    GameView& game = game_view(session_);
    // headless, a Game View polls the platform as an offscreen player does, so the input game.* injects lands
    if (!headless_ || game.host() != nullptr) host_.poll_events();
    session_.set_stroke_held(stroke_held(session_));
    sync_fly_pointer();
    if (right_click_.open && (right_click_.held += std::min(dt, kClickFrame)) > kClickSeconds) right_click_.open = false;
    // a Play whose compile ended starts here, where a pressed Play would have started: before the Game View's frame and the tick
    game.record_pipelines(session_.play_ready() || session_.playing());
    if (!scene_view(session_).shaders_ready()) {
        if (std::size_t done = 0, total = 0; session_.play_ready()) { (void)scene_view(session_).preparing(done, total); (void)session_.start_step(Session::kShaders, done, total); }
    } else if (session_.play_ready() && !game.renderer_ready()) game.renderer_progress();
    else if (!session_.play_written()) (void)session_.start_step(Session::kSavingEdits);
    else (void)session_.start_ready_play();
    // outside the device frame: a frame a stray gate call opened ends, then the Game View's annotation requests and tier change
    game.begin_frame();
    finish_pending_release();
    if (session_.playing()) scene_view(session_).prepare_animation_view();
    if (parts_seen_ != session_.engine_parts_revision) {
        parts_seen_ = session_.engine_parts_revision;
        (void)host_.painter().fonts().retry_unread_faces();
        scripting::bindings::retry_ui_fonts();
    }
    if (!game.annotate_overlay_open()) session_.tick(session_.playing() ? std::min(dt, 0.1f) : dt);  // a frame after an idle wait that starts play mode steps the game at most 0.1 s
    if (find_tile_palette(session_) != nullptr) tile_palette(session_).tick();
    scene_view(session_).finish_pick();
    sync_schema_panels();
    sync_game_view();
    // the Game View presents into the editor's device frame, which its gate opens; the windows draw in the same frame (manual 14, "Game view")
    const std::uint64_t game_renders = game.stats().renders;
    if (std::string game_error; !game.present(session_.playing() ? std::min(dt, 0.1f) : dt, game_error) && game_error != game_error_) { game_error_ = game_error; session_.log(core::Severity::Warning, "game", game_error); }
    const bool game_drawn = game.stats().renders != game_renders;
    // the asset watcher walks the assets folder: once a second, never per frame
    asset_poll_ += dt;
    if (!session_.stroke_held() && (asset_poll_ >= kAssetPollInterval || session_.asset_walk_ended() || session_.asset_poll_requested())) {
        asset_poll_ = 0;
        if (session_.walks_beside()) session_.poll_assets_in_background(); else session_.poll_assets();
    }
    if (system_menus_) for (const std::function<void()>& run : platform::take_menu_bar_choices()) run();
    if (choice_ != nullptr) {
        const std::unique_ptr<Choice> chosen = std::move(choice_);
        close_overlay();
        if (!chosen->command.empty()) choose(chosen->command, chosen->params);
    }
    if (advance_file_question(session_)) {
        open_overlay("files", {});
        if (overlay_ != "files") end_file_question(session_);
    }
    if (overlay_ == "files" && !files_asked(session_)) close_overlay();
    if (!host_.windows().empty())
        if (ui::Menu& menu = host_.main_window().doc->menu(); menu.bar_element() == "menu-Tools")
            if (const std::string state = tools_menu_state(session_); std::exchange(tools_shown_, state) != state) menu.refill(rows_of("Tools"));
    if (scene_menu_due_ && !session_.reading_scenes() && !rebuild_ && session_.project_revision() == framed_project_) open_scene_menu();
    if (const bool locked = session_.inspector_lock() != nullptr; locked != inspector_locked_) { inspector_locked_ = locked; rebuild_ = true; }  // the lock's button
    // a menu opens on the window as it stays: a rebuild that is due comes first
    const bool menu_waits = session_.window_request.starts_with("menu:") && (rebuild_ || session_.project_revision() != framed_project_);
    if (!session_.window_request.empty() && !menu_waits) {
        const std::string req = session_.window_request;
        session_.window_request.clear();
        const std::size_t colon = req.find(':');
        const std::string op = req.substr(0, colon), arg = colon == std::string::npos ? std::string() : req.substr(colon + 1);
        if (op == "show_material") {
            (void)show_panel("assets");
            (void)show_panel("inspector");
        } else if (op == "show") (void)show_panel(arg);
        else if (op == "palette") (void)show_palette(arg);
        else if (op == "about") open_overlay("about", {});
        else if (op == "menu") (void)open_menu(arg);
        else if (op == "undock") (void)undock_panel(arg);
        else if (op == "close") { (void)layout_.close(arg); session_.layout = layout_.to_json(); rebuild_ = true; }
        else if (op == "dock") {
            // panel, beside and edge, one per line (a window's panel id holds a colon)
            const std::size_t first = arg.find('\n'), second = arg.find('\n', first + 1);
            if (DockEdge edge; second != std::string::npos && parse_dock_edge(arg.substr(second + 1), edge) &&
                layout_.dock(arg.substr(0, first), arg.substr(first + 1, second - first - 1), edge)) {
                session_.layout = layout_.to_json();
                rebuild_ = true;
            }
        }
        else if (op == "reset") { close_floating_windows(); layout_.reset_default(); session_.active_layout = "Default"; session_.layout = layout_.to_json(); rebuild_ = true; }
        else if (op == "layout_apply") {
            close_floating_windows();
            if (!session_.layout.is_null()) (void)layout_.from_json(session_.layout);
            else layout_.reset_default();
            session_.layout = layout_.to_json();
            rebuild_ = true;
        } else if (op == "maximise") {
            if (arg.empty()) (void)layout_.unmaximise();
            else if (layout_.maximised() != arg) (void)layout_.maximise(arg);
            session_.layout = layout_.to_json();
            rebuild_ = true;
        } else if (op == "quit") host_.request_quit();
    }
    if (starts_empty()) {
        start_.run_request(session_, host_.windows().empty() ? 0 : host_.main_window().window);
        if (start_.wants_rebuild()) rebuild_ = true;
    }
    // the one place a project changes, whatever opened or closed it
    if (session_.project_revision() != framed_project_) project_changed();
    const auto& project_code = editor_code(session_);
    if (std::exchange(windows_revision_, project_code.windows_revision) != project_code.windows_revision) {
        for (const auto& id : project_panels_) {
            if (const auto it = project_code.windows.find(id); it != project_code.windows.end() && !it->second.info.overlay) continue;
            if (layout_.close(id)) session_.layout = layout_.to_json();
            panels_.erase(id);
        }
        project_panels_.clear();
        for (const auto& [id, window] : project_code.windows) if (!window.info.overlay) project_panels_.push_back(id);
        rebuild_ = true;
    }
    if (const scene::Project* const opening = session_.project_opening(); std::exchange(shown_opening_, opening) != opening) rebuild_ = true;
    if (system_menus_ && menu_preferences_ != user_preferences_revision(session_)) {
        menu_preferences_ = user_preferences_revision(session_);
        if (settings_shortcut_ != shortcut_label(command_shortcut(session_, "prefs.open"))) {
            platform::remove_menu_bar();
            system_menus_ = install_system_menus();
            if (!system_menus_) rebuild_ = true;
        }
    }
    if (check_disk_ && !session_.stroke_held() && session_.files_running().empty() && session_.files_held_elsewhere().empty()) {
        check_disk_ = false;
        session_.check_disk(std::exchange(came_back_, false));
        session_.check_prefab_files();
    }
    if (const std::int64_t closed = platform::message_box_closed_ns(); closed != box_seen_) {
        box_seen_ = closed;
        box_until_ = platform::monotonic_ns() + 1'000'000'000;
    }
    // the tour's coach mark follows its step; a step may bring up its panel first
    if (session_.has_project()) {
        const TourView tour = tour_observe(session_);
        if (tour.revision != framed_tour_) {
            framed_tour_ = tour.revision;
            rebuild_ = true;
            if (tour.active && tour.this_session && !tour.current.show.empty()) (void)show_panel(tour.current.show);
        }
    }
    sync_floating_windows();
    if (session_.said_revision() != status_revision_) { status_revision_ = session_.said_revision(); status_age_ = 0; }
    else status_age_ += static_cast<double>(dt);
    if (!rebuild_ && status_key() != status_key_)
        if (ui::Element* bar = host_.main_window().doc->root().find("status")) host_.main_window().doc->rebuild(*bar, [&](ui::Element& into) { show_status(into); });
    // digits are equally wide, so a count of as many digits changes no box
    if (ui::Element* edits = rebuild_ ? nullptr : host_.main_window().doc->root().find("status-edits")) {
        const std::string text = std::to_string(session_.edit_count()) + " edits";
        if (text.size() == edits->text().size()) edits->repaint_text(text); else edits->set_text(text);
    }
    if (memory_age_ += static_cast<double>(dt); memory_age_ >= 1) {
        memory_age_ = 0;
        if (ui::Element* memory = rebuild_ ? nullptr : host_.main_window().doc->root().find("status-memory"))
            if (const std::string text = memory_text(); text != memory->text()) { if (text.size() == memory->text().size()) memory->repaint_text(text); else memory->set_text(text); }
    }
    if (images_->thumbs().pump()) for (const auto& w : host_.windows()) w->dirty = true;
    // the toolbar follows the session: play state, pause, the scene title
    if (std::string title = window_title(); title != window_title_) {
        window_title_ = std::move(title);
        if (const platform::WindowId id = host_.main_window().window; id != 0) platform::set_window_title(id, window_title_);
    }
    const std::string toolbar_key = title_text() + (session_.playing() ? "|playing" : "") + (session_.paused() ? "|paused" : "") + (session_.play_build() != 0 ? "|compiling" : session_.play_ready() || session_.play_starting() || session_.play_waits() ? "|waiting" : "") + (session_.play_start_is_stuck() ? "|stuck" : "");
    if (toolbar_key != toolbar_key_) { toolbar_key_ = toolbar_key; if (!rebuild_) if (ui::Element* bar = host_.main_window().doc->root().find("toolbar")) build_toolbar(*bar); }
    if (session_.play_ready() || session_.play_starting())
        if (ui::Element* line = host_.main_window().doc->root().find("play-starting"); line != nullptr && line->text() != play_wait_text()) { line->set_text(play_wait_text()); host_.main_window().dirty = true; }
    // a window paints when something in it changed; play mode paints every window every frame
    const bool playing = session_.playing();
    SceneView& scene = scene_view(session_);
    if (host_.renderer() != nullptr) scene.use_device(host_.device());
    // a view renders only while its tab is the active one of its group, docked or floating
    const DockNode* scene_group = layout_.find_panel("viewport");
    const bool shown = scene_group && scene_group->active < scene_group->tabs.size() && scene_group->tabs[scene_group->active] == "viewport";
    scene.set_visible(shown);
    if ((!shown || playing) && session_.find_command_state("roads")) road_window::cancel(road_window::state(session_));
    scene.rest_unseen();
    scene.take_pictures();  // of the frames before
    scene.set_in_front(headless_ || !session_.view_animate || scene_in_front());
    fly_camera(dt);
    graph_preview(session_).advance(session_, std::min(dt, 0.1f), scene.wanted());
    scene.advance_clock(std::min(dt, 0.1f));
    (void)scene.advance_preview(playing ? 0.0f : std::min(dt, 0.1f));  // a playing clip preview moves with real time
    const bool scene_stale = !headless_ && scene.wanted() && scene.stale();  // a camera move or an edit the viewport has not drawn
    framed_work_ = core::work_revision();
    const bool materials_ready = images_ != nullptr && images_->pump_material_previews();
    const bool previews_ready = materials_ready || (images_ != nullptr && images_->registered_sources_moved());
    host_.begin_pass();
    const bool rebuild = rebuild_ && !session_.stroke_held();  // new elements would take the stroke from the pen
    std::vector<bool> window_force(host_.windows().size(), false);
    for (std::size_t wi = 0; wi < host_.windows().size(); ++wi) {
        ui::HostWindow& w = *host_.windows()[wi];
        bool force = rebuild || playing || scene_stale || game_drawn || previews_ready;
        if (rebuild) build_window(w);
        if (refresh_panels(w, dt)) force = true;
        window_force[wi] = force || (!headless_ && images_->views().stale(w));
    }
    prune_material_previews();
    images_->views().begin_frame();
    scene_rendered_this_frame_ = false;
    bool notice_goes = false;
    for (std::size_t wi = 0; wi < host_.windows().size(); ++wi) {
        ui::HostWindow& w = *host_.windows()[wi];
        const bool painted = host_.present(w, dt, window_force[wi]);
        if (painted && crash_notice_.shown() && w.tag == static_cast<std::size_t>(-1)) notice_goes = !crash_notice_.drawn();
    }
    if (!scene_rendered_this_frame_ && scene.wanted()) scene.draw_pictures();  // a view at rest is in no window's frame
    scene_rendered_this_frame_ = false;
    end_device_frame(this);  // headless no window drew: the frame the Game View's gate opened ends here
    if (host_.device() != nullptr) host_.device()->reclaim_deferred();
    if (rebuild) { rebuild_ = notice_goes; session_.layout = layout_.to_json(); }
    if (!session_.playing() || session_.play_frames() == 0 || session_.play_starting()) picture_frames_ = 0;
    else if (session_.plays() != timed_plays_ && session_.play_pressed_ns() != 0) {
        if (game_drawn || ++picture_frames_ >= 4) {
            timed_plays_ = session_.plays();
            picture_frames_ = 0;
            if (game_drawn && session_.awaiting_profile_picture()) sample_profile_memory(session_, true);
            const auto elapsed = platform::monotonic_ns() - session_.play_pressed_ns();
            session_.finish_picture_wait(game_drawn);
            if (game_drawn) {
                char seconds[32];
                std::snprintf(seconds, sizeof(seconds), "%.3f", static_cast<double>(elapsed) / 1e9);
                session_.log(core::Severity::Info, "editor", std::string("start: ") + (session_.play_first() ? "play-first " : "play-again ") + seconds + " s");
            }
        }
    }
    framed_version_ = session_.version();
    framed_console_ = session_.console_revision();
    framed_schema_ = schema::registration_revision();
    if (!host_.quit_requested()) return true;
    const Quit quit = may_quit();
    if (quit == Quit::Stay) {
        session_.restart_with.clear();
        session_.restart = Session::Restart::None;
        host_.withdraw_quit();
        (void)platform::refuse_quit();
    }
    return quit != Quit::Go;
}

// Asked at the end of each frame while the window is to close: Wait as long as what is unsaved is still written beside the frames.
EditorApp::Quit EditorApp::may_quit() {
    if (headless_ || platform::batch_mode()) return Quit::Go;
    CommandResult r;
    const bool waited = static_cast<bool>(quit_answer_);
    if (!waited) {
        r = settled_first(session_, "window.quit", {}, UnsavedScope::Project, {}, {}, GivesUp::First, [](Session&, const Closing&) { return CommandResult::success(); });
        quit_answer_ = std::move(r.later);
        if (quit_answer_) return Quit::Wait;
    } else if (!quit_answer_(session_, r)) return Quit::Wait;
    quit_answer_ = nullptr;
    if (r.ok) return session_.unsaved_in(UnsavedScope::Project, {}).empty() ? Quit::Go : Quit::Wait;  // an edit since is asked about in the next frame
    if (r.error == kUnsavedCancelled) return Quit::Stay;
    session_.log(core::Severity::Error, "editor", r.error);
    // a save that ran beside the frames has told its failure itself
    if (!waited) (void)platform::message_box({"The changes could not be saved", r.error, platform::MessageKind::Error, platform::MessageButtons::Ok, host_.main_window().window});
    return Quit::Stay;
}

void EditorApp::bind_questions() {
    const auto ask = [this](std::string_view title, const std::string& text, platform::MessageButtons buttons) {
        platform::MessageBoxDesc box;
        box.title = title;
        box.text = text;
        box.kind = platform::MessageKind::Question;
        box.buttons = buttons;
        box.parent = host_.main_window().window;
        return platform::message_box(box);
    };
    session_.ask_editor_author = [ask](const std::string& identity) {
        return ask("Accept this key for editor packages?", "Compare the fingerprint with the author.\n\n" + identity,
                   platform::MessageButtons::YesNo) == platform::MessageResult::Yes;
    };
    session_.ask_extensions = [ask](const std::string& folder) {
        return ask("Trust editor extensions?", "Allow JAGE to run your installed editor tools and compile and run this project's editor folder?\n\n" + folder +
                   "\n\nOpen only projects from people you trust. You can change this later in Tools.", platform::MessageButtons::YesNo) == platform::MessageResult::Yes;
    };
    session_.ask_unsaved = [ask](const std::string& what) {
        const platform::MessageResult r = ask("Save the changes before closing?", "Unsaved: " + what + ". Without saving, the project stays as it was last saved. What is given up is kept in the project's cache, in recovery/kept.", platform::MessageButtons::SaveChanges);
        return r == platform::MessageResult::Yes ? UnsavedAnswer::Save : r == platform::MessageResult::No ? UnsavedAnswer::Discard : UnsavedAnswer::Cancel;
    };
    session_.ask_recover = [ask](const std::string& what) {
        const platform::MessageResult r = ask("Recover unsaved work?", "An earlier session ended without saving:\n" + what + "\n\nRecovered work opens unsaved. Discarded copies stay in the project's cache, in recovery/kept.", platform::MessageButtons::Recover);
        return r == platform::MessageResult::Yes ? RecoverAnswer::Keep : r == platform::MessageResult::No ? RecoverAnswer::Restore : RecoverAnswer::Later;
    };
    session_.ask_reload = [ask](const std::string& documents, bool unsaved) {
        const platform::MessageResult r = ask("Files changed on disk", "Another program changed: " + documents + ".\n\nReload opens the files" + (unsaved ? " in place of your unsaved changes" : "") + ". Keep Mine lets your next save replace them. What is replaced stays in the project's cache, in recovery/kept.", platform::MessageButtons::Reload);
        return r == platform::MessageResult::Yes ? ReloadAnswer::Reload : r == platform::MessageResult::No ? ReloadAnswer::KeepMine : ReloadAnswer::Later;
    };
    session_.tell_save_failed = [this](const std::string& text) { (void)platform::message_box({"The changes could not be saved", text, platform::MessageKind::Error, platform::MessageButtons::Ok, host_.main_window().window}); };
    session_.ask_save_rest = [ask](const std::string& text) { return ask("Save the rest?", text, platform::MessageButtons::YesNo) == platform::MessageResult::Yes; };
    session_.ask_overwrite = [ask](const std::string& text) { return ask("Replace files on disk?", text, platform::MessageButtons::YesNo) == platform::MessageResult::Yes; };
    const auto ask_safe = [this](std::string_view title, const std::string& text) {
        platform::MessageBoxDesc box;
        box.title = title;
        box.text = text;
        box.kind = platform::MessageKind::Question;
        box.buttons = platform::MessageButtons::YesNo;
        box.safe_default = true;
        box.parent = host_.main_window().window;
        return platform::message_box(box) == platform::MessageResult::Yes;
    };
    session_.ask_drop_strokes = [ask_safe](const std::string& text) { return ask_safe("Take older changes of the ground away?", text); };
    session_.ask_empty_names = [ask_safe](const std::string& text) { return ask_safe("Empty names of deleted objects?", text); };
    session_.ask_fit_bounds = [ask](const std::string& text) { return ask("Set this box?", text, platform::MessageButtons::YesNo) == platform::MessageResult::Yes; };
    session_.ask_delete_documents = [ask_safe](const std::string& text) { return ask_safe("Delete scenes and prefabs?", text); };
    session_.ask_clear_cache = [ask_safe](const std::string& text) { return ask_safe("Clear the project cache?", text); };
    session_.ask_engine_part = [ask](const std::string& text) { return ask("Download parts of the engine?", text, platform::MessageButtons::YesNo) == platform::MessageResult::Yes; };
    ask_before_engine_parts();
}

double EditorApp::idle_wait() const {
    if (headless_ && (session_.play_waits_for_job() || game_view(session_).renderer_starts())) return 1.0 / 60;  // no picture says so, and a client's call ends the wait
    if (host_.rests()) return 1.0 / 60;
    if ((rebuild_ && !session_.stroke_held()) || choice_ != nullptr || session_.playing() || (session_.play_starting() && !session_.play_ready()) || audition_running(session_) || !session_.window_request.empty()) return 0;
    if (session_.version() != framed_version_ || session_.console_revision() != framed_console_ || schema::registration_revision() != framed_schema_ || core::work_revision() != framed_work_) return 0;  // work, a command or schema change from outside a frame
    if (!headless_) {
        const SceneView& scene = scene_view(session_);
        if (images_) for (const auto& w : host_.windows()) if (images_->views().stale(*w)) return 0;
        if (scene.needs_frames() || scene.pick_waits() || (scene.wanted() && graph_preview(session_).running())) return 0;
    }
    if (const auto* roads = session_.find_command_state("roads")) {
        const auto& plan = static_cast<const road_window::State&>(*roads);
        if (plan.top && (plan.pending || (plan.draft && plan.draft->pending))) return 1.0 / 120;
    }
    if (const SceneTools* tools = find_scene_tools(session_); tools != nullptr && tools->waiting()) return 0;  // also under another tab and without a window
    if (const ViewTools* tools = find_view_tools(session_); tools != nullptr && tools->waiting()) return 0;
    if (const ObjectBrush* brush = find_object_brush(session_); brush != nullptr && brush->waiting()) return 0;
    if (const TilePalette* tp = find_tile_palette(session_); tp != nullptr && tp->fill_pending()) return 0;
    if (std::size_t done = 0, total = 0; session_.play_ready()) return session_.play_waits_for_debugger() ? 1.0 / 4 : scene_view(session_).preparing(done, total) ? 1.0 / 30 : 0;  // its line counts
    if (scene_menu_due_) return 0;
    if (session_.commands_wait() || streams_closing()) return 1.0 / 60;
    if (files_asked(session_)) return 1.0 / 20;  // no event says that a desktop's chooser ended
    if (right_click_.open && scene_view(session_).fly.active) return 1.0 / 60;  // its time counts in frames
    if (images_ != nullptr && images_->thumbs().busy()) return 1.0 / 60;
    if (sequence_preview(session_).running || game_view(session_).stale()) return 0;  // Edit Mode redraws on change only
    if (sequence_preview(session_).waiting) return 1.0 / 60;
    if (images_ != nullptr && images_->has_ready_material_previews()) return 0;
    if (images_ != nullptr && images_->registered_sources_moved()) return 0;
    if (motion_preview(session_).runs()) return 1.0 / 60;
    double status = status_entry() != nullptr && session_.unread_error() == nullptr ? kStatusSeconds - status_age_ : 1e9;
    if (!session_.running_work().empty() || !session_.files_running().empty()) status = std::min(status, 0.5);  // its seconds count, and an operation's records wait to be read
    const double look = game_view(session_).look_wait();  // the Game View's look at its documents' files (hot reload)
    const double picture = scene_view(session_).pictures_come() ? 1.0 / 60 : kIdleHeartbeat;  // no event says that the GPU has a client's picture
    return std::min({host_.idle_wait(kIdleHeartbeat), static_cast<double>(session_.timer_due()), look, status, picture, session_.stroke_held() ? kIdleHeartbeat : session_.asset_pass_wait()});
}

// Headless frames lay out the tab but skip the paint that normally gives the game its area.
void EditorApp::fit_game_to_tab() {
    ui::HostWindow& w = host_.main_window();
    ui::Element* panel = content(w, "game");
    if (panel == nullptr) return;
    if (const auto* canvas = panel->find("game-canvas")) {
        const auto& r = canvas->box().world;
        game_view(session_).set_area(r.x, r.y, r.width, r.height);
    }
}

bool EditorApp::screenshot(std::vector<std::uint8_t>& out, std::string& error) {
    if (host_.windows().empty()) { error = "no window"; return false; }
    end_device_frame(this);  // the picture draws in device frames of its own
    if (host_.device()->capabilities().backend == rhi::Backend::Null) { error = "no native backend"; return false; }
    ui::HostWindow& w = host_.main_window();
    if (rebuild_) { build_window(w); rebuild_ = false; }
    if (headless_ && content(w, "game")) {
        sync_game_view();
        (void)w.doc->update();
        fit_game_to_tab();
    }
    refresh_panels(w, 0);
    prune_material_previews();
    if (images_ != nullptr) {
        images_->wait_material_previews();
        images_->set_sync_material_previews(true);
    }
    const bool ok = host_.screenshot(w, out, error);
    if (images_ != nullptr) images_->set_sync_material_previews(false);
    return ok;
}

}  // namespace jage::editor
