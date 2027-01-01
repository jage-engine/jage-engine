// Pictures of texture, material, model and prefab assets off the frame: heavy work never runs on the paint thread (manual 14, "Project window").
#include "jage/editor/asset_thumbs.hpp"

#include <algorithm>
#include <charconv>
#include <mutex>
#include <optional>
#include <utility>

#include "thumb_render.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/hash.hpp"
#include "jage/editor/session.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/window.hpp"
#include "jage/scene/project.hpp"

namespace jage::editor {

struct AssetThumbs::Done {
    std::string name;
    core::Sha256 hash;
    std::uint64_t db_rev = 0;
    std::uint64_t prefab_rev = 0;
    std::uint64_t doc_rev = 0;
    std::uint32_t width = 0, height = 0;
    std::vector<std::uint8_t> rgba;
    bool is_texture = false;
    bool unchanged = false;
};
struct AssetThumbs::Mailbox {
    std::mutex mutex;
    std::vector<Done> done;
    std::atomic<bool> gone{false};  // nobody takes a picture any more: a queued job makes none
};

namespace {
// The image within `size` x `size`, each pixel the mean of the pixels it covers.
void shrink(const assets::Image& img, std::uint32_t size, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& out) {
    const std::uint64_t longest = std::max(img.width, img.height), side = std::min<std::uint64_t>(size, longest);
    width = static_cast<std::uint32_t>(std::max<std::uint64_t>(1, img.width * side / longest));
    height = static_cast<std::uint32_t>(std::max<std::uint64_t>(1, img.height * side / longest));
    out.resize(static_cast<std::size_t>(width) * height * 4);
    for (std::uint32_t y = 0; y < height; ++y) {
        const auto y0 = static_cast<std::uint32_t>(std::uint64_t{y} * img.height / height), y1 = std::max(y0 + 1, static_cast<std::uint32_t>(std::uint64_t{y + 1} * img.height / height));
        for (std::uint32_t x = 0; x < width; ++x) {
            const auto x0 = static_cast<std::uint32_t>(std::uint64_t{x} * img.width / width), x1 = std::max(x0 + 1, static_cast<std::uint32_t>(std::uint64_t{x + 1} * img.width / width));
            std::uint64_t sum[4] = {0, 0, 0, 0};
            for (std::uint32_t sy = y0; sy < y1; ++sy) {
                const std::uint8_t* px = &img.pixels[(static_cast<std::size_t>(sy) * img.width + x0) * 4];
                for (std::uint32_t sx = x0; sx < x1; ++sx, px += 4) for (std::size_t c = 0; c < 4; ++c) sum[c] += px[c];
            }
            const std::uint64_t n = std::uint64_t{x1 - x0} * (y1 - y0);
            for (std::size_t c = 0; c < 4; ++c) out[(static_cast<std::size_t>(y) * width + x) * 4 + c] = static_cast<std::uint8_t>(sum[c] / n);
        }
    }
}
// Replicate whole texels on the thumbnail worker before the UI sampler filters a magnified sheet.
void magnify_pixels(std::uint32_t size, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
    const auto scale = size / std::max(width, height);
    if (scale < 2) return;
    const auto stride = static_cast<std::size_t>(width) * scale * 4;
    std::vector<std::uint8_t> pixels(stride * height * scale);
    for (std::size_t y = 0; y < height; ++y) {
        auto* row = pixels.data() + y * scale * stride;
        for (std::size_t x = 0; x < stride / 4; ++x)
            std::copy_n(rgba.data() + (y * width + x / scale) * 4, 4, row + x * 4);
        for (std::size_t i = 1; i < scale; ++i) std::copy_n(row, stride, row + i * stride);
    }
    width *= scale;
    height *= scale;
    rgba.swap(pixels);
}

// `kept`: the picture an earlier run made of this content
void make_texture(const std::string& file, const assets::PixelSettings& settings, const std::string& kept, std::uint32_t size, std::uint32_t& width, std::uint32_t& height, std::vector<std::uint8_t>& rgba) {
    std::vector<std::uint8_t> bytes;
    assets::Image img;
    std::string error;
    if (!kept.empty() && platform::read_file(kept, bytes) && assets::decode_image_rgba8(bytes, img, error) && img.width > 0 && img.height > 0 && img.width <= size && img.height <= size) {
        width = img.width;
        height = img.height;
        rgba = std::move(img.pixels);
        return;
    }
    if (!platform::read_file(file, bytes)) return;
    if (!assets::pixels_composed(file, settings)) {
        if (!assets::decode_image_rgba8(bytes, img, error)) return;
    } else if (assets::Image whole; !assets::decode_texture_pixels(file, bytes, settings, whole, error) || whole.format == assets::PixelFormat::RGBA32F || !assets::to_rgba8(std::move(whole), img, error)) return;
    if (img.width == 0 || img.height == 0) return;
    shrink(img, size, width, height, rgba);
    if (kept.empty() || !platform::create_directories(std::string(platform::parent_path(kept)))) return;
    assets::Image small;
    small.width = width;
    small.height = height;
    small.pixels = rgba;
    (void)platform::write_file(kept, assets::encode_png(small));
}

const OpenDocument* find_open_prefab(Session& s, std::string_view prefab_path) {
    const scene::Project* proj = s.project();
    if (proj == nullptr) return nullptr;
    for (const std::unique_ptr<OpenDocument>& d : s.documents()) {
        if (d == nullptr || !d->dirty) continue;
        std::string rel, err;
        if (proj->scene_relative(d->name, rel, err) && rel == prefab_path) return d.get();
    }
    return nullptr;
}

std::shared_ptr<scene::Document> clone_raw_document(const scene::Document& src) {
    auto dst = std::make_shared<scene::Document>();
    dst->set_name(src.name());
    dst->set_kind(src.kind());
    dst->singletons() = src.singletons();
    for (const scene::LocalId id : src.all()) {
        const scene::Entity* e = src.find(id);
        if (e == nullptr) continue;
        scene::Entity& copy = dst->create(e->name, e->parent, e->id, e->stable);
        copy.components = e->components;
        if (e->prefab != nullptr) copy.prefab = std::make_unique<scene::PrefabInstance>(*e->prefab);
    }
    return dst;
}
}  // namespace

AssetThumbs::~AssetThumbs() {
    if (mailbox_ != nullptr) mailbox_->gone.store(true, std::memory_order_release);
    clear_thumb_render_caches();
}

std::shared_ptr<const ThumbDbSnapshot> AssetThumbs::ensure_snapshot() {
    assets::Database* db = session_.assets();
    if (db == nullptr) return nullptr;
    const std::uint64_t proj_rev = session_.project_revision();
    const std::uint64_t db_rev = db->revision();
    if (snapshot_ != nullptr && snapshot_project_ == proj_rev && snapshot_db_rev_ == db_rev) return snapshot_;
    snapshot_ = build_thumb_db_snapshot(session_);
    snapshot_project_ = proj_rev;
    snapshot_db_rev_ = db_rev;
    return snapshot_;
}

bool AssetThumbs::resolve(std::string_view path, std::uint32_t size, ui::TextureRef& out, bool magnify) {
    assets::Database* db = session_.assets();
    if (db == nullptr || path.empty() || size == 0) return false;
    if (project_ != session_.project_revision()) {
        project_ = session_.project_revision();
        for (const auto& [name, e] : entries_) if (e.ref.key != 0) dropped_.push_back(e.ref.key);
        entries_.clear();
        wishes_.clear();
        snapshot_.reset();
        clear_thumb_render_caches();
        held_ = 0;
    }

    const bool is_prefab = path.starts_with("prefab:");
    const std::uint64_t db_rev = db->revision();
    const std::uint64_t prefab_rev = is_prefab ? session_.prefab_revision() : 0;
    std::uint64_t doc_rev = 0;
    bool is_texture = false;
    core::Sha256 tex_hash;

    if (is_prefab) {
        const std::string_view rel = path.substr(7);
        if (session_.project() == nullptr || rel.empty()) return false;
        if (const OpenDocument* d = find_open_prefab(session_, rel)) doc_rev = d->revision;
    } else {
        const auto record = db->find_path(path);
        if (record == nullptr) return false;
        is_texture = record->kind == assets::Kind::Texture;
        const bool is_model = record->kind == assets::Kind::Model;
        const bool is_mat = record->path.ends_with(".material.json");
        if (!is_texture && !is_model && !is_mat) return false;
        tex_hash = assets::pixels_hash(*record);
    }

    if (magnify && (!is_texture || size > 1024)) return false;
    const std::string name = std::to_string(size) + (magnify ? "+:" : ":") + std::string(path);
    Entry& e = entries_[name];
    e.seen = frame_;
    const bool stale = is_texture
        ? (!e.known || !e.has_hash || !(e.hash == tex_hash))
        : (!e.known || e.db_rev != db_rev || e.prefab_rev != prefab_rev || e.doc_rev != doc_rev);
    if (stale && !e.working) {
        if (is_texture) { e.hash = tex_hash; e.has_hash = true; }
        e.db_rev = db_rev;
        e.prefab_rev = prefab_rev;
        e.doc_rev = doc_rev;
        e.known = true;
        if (wait_) start(name);
        else { if (e.wanted) std::erase(wishes_, name); e.wanted = true; wishes_.push_back(name); }
    } else if (e.wanted && !e.working && (wishes_.empty() || wishes_.back() != name)) {
        // still looked at: before what scrolled out of sight
        std::erase(wishes_, name);
        wishes_.push_back(name);
    }
    if (wait_) (void)pump();
    out = entries_[name].ref;
    return out.key != 0;
}

void AssetThumbs::start(const std::string& name) {
    Entry& e = entries_[name];
    e.wanted = false;
    assets::Database* db = session_.assets();
    if (db == nullptr) return;
    const std::size_t colon = name.find(':');
    if (colon == std::string::npos) return;
    std::uint32_t size = 0;
    (void)std::from_chars(name.data(), name.data() + colon, size);
    const std::string_view rel = std::string_view(name).substr(colon + 1);
    if (size == 0 || rel.empty()) return;

    if (mailbox_ == nullptr) mailbox_ = std::make_shared<Mailbox>();
    const bool is_prefab = rel.starts_with("prefab:");

    if (!is_prefab) {
        const auto record = db->find_path(rel);
        if (record == nullptr) return;
        if (record->kind == assets::Kind::Texture) {
            const std::string file = db->checked_file(rel);
            if (file.empty()) return;
            std::string kept, error;
            if (!session_.cache_file("thumbnails/" + e.hash.hex() + "-" + std::to_string(size) + ".png", kept, error)) kept.clear();
            assets::PixelSettings pixels;
            const auto manifest = db->manifest_snapshot();
            if (const assets::ManifestEntry* entry = manifest->find_path(rel)) (void)assets::parse_pixel_settings(rel, entry->settings, pixels, error);
            e.working = true;
            ++running_;
            const bool magnify = colon > 0 && name[colon - 1] == '+';
            const auto work = [mailbox = mailbox_, name, hash = e.hash, file, pixels, kept, size, magnify] {
                if (mailbox->gone.load(std::memory_order_acquire)) return;
                Done d{name, hash, 0, 0, 0, 0, 0, {}, true, false};
                make_texture(file, pixels, kept, size, d.width, d.height, d.rgba);
                if (magnify && !d.rgba.empty()) magnify_pixels(size, d.width, d.height, d.rgba);
                { const std::lock_guard lock(mailbox->mutex); mailbox->done.push_back(std::move(d)); }
                platform::wake_events();
            };
            if (wait_) { work(); return; }
            jobs::JobDesc job;
            job.name = "thumbnail";
            job.subsystem = "editor";
            job.fn = work;
            job.background = true;
            jobs::run(std::move(job));
            return;
        }
    }

    const std::shared_ptr<const ThumbDbSnapshot> snap = ensure_snapshot();
    if (snap == nullptr) return;
    const std::uint64_t db_rev = e.db_rev;
    const std::uint64_t prefab_rev = e.prefab_rev;
    const std::uint64_t doc_rev = e.doc_rev;
    const std::optional<core::Sha256> prev = (e.has_hash && e.ref.key != 0) ? std::optional<core::Sha256>(e.hash) : std::nullopt;

    if (is_prefab) {
        const std::string prefab_path(rel.substr(7));
        std::shared_ptr<const scene::Document> dirty_raw;
        if (const OpenDocument* d = find_open_prefab(session_, prefab_path); d != nullptr && d->doc != nullptr) {
            dirty_raw = clone_raw_document(*d->doc);
        }
        e.working = true;
        ++running_;
        const auto work = [mailbox = mailbox_, name, snap, prefab_path, dirty_raw, size, prev, db_rev, prefab_rev, doc_rev] {
            if (mailbox->gone.load(std::memory_order_acquire)) return;
            Done d{name, {}, db_rev, prefab_rev, doc_rev, 0, 0, {}, false, false};
            ThumbRenderResult res;
            if (render_prefab_thumb(*snap, prefab_path, dirty_raw, size, prev ? &*prev : nullptr, res)) {
                d.hash = res.hash;
                d.width = res.width;
                d.height = res.height;
                d.rgba = std::move(res.rgba);
                d.unchanged = res.unchanged;
            }
            { const std::lock_guard lock(mailbox->mutex); mailbox->done.push_back(std::move(d)); }
            platform::wake_events();
        };
        if (wait_) { work(); return; }
        jobs::JobDesc job;
        job.name = "thumbnail";
        job.subsystem = "editor";
        job.fn = work;
        job.background = true;
        jobs::run(std::move(job));
        return;
    }

    const ThumbAssetEntry* entry = snap->find_path(rel);
    if (entry == nullptr) return;
    const std::size_t entry_idx = static_cast<std::size_t>(entry - snap->entries.data());
    e.working = true;
    ++running_;
    const auto work = [mailbox = mailbox_, name, snap, entry_idx, size, prev, db_rev, prefab_rev, doc_rev] {
        if (mailbox->gone.load(std::memory_order_acquire)) return;
        Done d{name, {}, db_rev, prefab_rev, doc_rev, 0, 0, {}, false, false};
        const ThumbAssetEntry& te = snap->entries[entry_idx];
        ThumbRenderResult res;
        const bool ok = te.is_material
            ? render_material_thumb(*snap, te, size, prev ? &*prev : nullptr, res)
            : render_model_thumb(*snap, te, size, prev ? &*prev : nullptr, res);
        if (ok) {
            d.hash = res.hash;
            d.width = res.width;
            d.height = res.height;
            d.rgba = std::move(res.rgba);
            d.unchanged = res.unchanged;
        }
        { const std::lock_guard lock(mailbox->mutex); mailbox->done.push_back(std::move(d)); }
        platform::wake_events();
    };
    if (wait_) { work(); return; }
    jobs::JobDesc job;
    job.name = "thumbnail";
    job.subsystem = "editor";
    job.fn = work;
    job.background = true;
    jobs::run(std::move(job));
}

bool AssetThumbs::take(Done d) {
    --running_;
    const auto it = entries_.find(d.name);
    if (it == entries_.end()) return false;
    Entry& e = it->second;
    e.working = false;
    if (d.is_texture) {
        if (!(d.hash == e.hash)) { e.known = false; return false; }  // the file changed while it decoded: asked again at the next paint
    } else if (d.db_rev != e.db_rev || d.prefab_rev != e.prefab_rev || d.doc_rev != e.doc_rev) {
        e.known = false;
    }
    if (d.unchanged) {
        e.hash = d.hash;
        e.has_hash = true;
        return false;
    }
    if (d.rgba.empty()) return false;  // no picture: the type's tile stays
    e.hash = d.hash;
    e.has_hash = true;
    if (e.ref.key == 0) e.ref.key = (core::fnv1a64("asset-thumb") + ++next_key_) | (std::uint64_t{1} << 63);
    held_ = held_ - e.bytes + d.rgba.size();
    e.bytes = d.rgba.size();
    e.ref.width = d.width;
    e.ref.height = d.height;
    pictures_.push_back(Picture{e.ref.key, d.width, d.height, std::move(d.rgba)});
    return true;
}

bool AssetThumbs::pump() {
    ++frame_;
    std::vector<Done> done;
    if (mailbox_ != nullptr) { const std::lock_guard lock(mailbox_->mutex); done.swap(mailbox_->done); }
    bool came = false;
    for (Done& d : done) if (take(std::move(d))) came = true;
    // without a running pool a job runs here: one a frame then
    const std::size_t most = jobs::started() ? kJobs : 1;
    while (!wishes_.empty() && running_ < most) {
        const std::string name = std::move(wishes_.back());
        wishes_.pop_back();
        Entry& e = entries_[name];
        if (e.seen + 120 < frame_) { e.wanted = e.known = false; continue; }  // scrolled past long ago: asked again when it is seen again
        start(name);
    }
    if (came) trim();
    return came;
}

void AssetThumbs::trim() {
    if (held_ <= kMemory) return;
    std::vector<std::pair<std::uint64_t, std::string>> old;
    for (const auto& [name, e] : entries_) if (e.ref.key != 0 && !e.working && e.seen + 2 < frame_) old.emplace_back(e.seen, name);
    std::sort(old.begin(), old.end());
    for (const auto& [seen, name] : old) {
        if (held_ <= kMemory * 3 / 4) break;
        const Entry& e = entries_[name];
        held_ -= e.bytes;
        dropped_.push_back(e.ref.key);
        entries_.erase(name);
    }
}

std::vector<AssetThumbs::Picture> AssetThumbs::take_pictures() { return std::exchange(pictures_, {}); }
std::vector<std::uint64_t> AssetThumbs::take_dropped() { return std::exchange(dropped_, {}); }

}  // namespace jage::editor
