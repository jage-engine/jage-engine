#include "jage/ui/localized_assets.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "jage/assets/font.hpp"
#include "jage/assets/sprite.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/platform/thread.hpp"
#include "jage/ui/text_layout.hpp"

namespace jage::ui {
namespace {

std::string lower_ascii(std::string_view in) {
    std::string out(in);
    for (char& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

bool is_font_ext(std::string_view ext) noexcept {
    const std::string e = lower_ascii(ext);
    return e == ".ttf" || e == ".otf" || e == ".ttc";
}

bool is_image_ext(std::string_view ext) noexcept {
    const std::string e = lower_ascii(ext);
    return e == ".png" || e == ".jpg" || e == ".jpeg" || e == ".tga" || e == ".hdr" || e == ".exr" || e == ".tif" || e == ".tiff" || e == ".bmp" || e == ".webp";
}

bool is_audio_ext(std::string_view ext) noexcept {
    const std::string e = lower_ascii(ext);
    return e == ".wav" || e == ".flac" || e == ".ogg" || e == ".mp3";
}

bool is_video_ext(std::string_view ext) noexcept {
    const std::string e = lower_ascii(ext);
    return e == ".mp4" || e == ".webm" || e == ".mov" || e == ".m4v";
}

std::string_view classify_extension(std::string_view path) noexcept {
    const std::string_view ext = platform::extension(path);
    if (is_font_ext(ext)) return "font";
    if (is_image_ext(ext)) return "texture";
    if (is_audio_ext(ext)) return "audio";
    if (is_video_ext(ext)) return "video";
    return ext.empty() ? std::string_view("other") : ext;
}

bool parse_hex_id(std::string_view text, assets::AssetId& out) noexcept {
    if (text.size() != 16) return false;
    std::uint64_t v = 0;
    const auto [ptr, ec] = std::from_chars(text.data(), text.data() + text.size(), v, 16);
    if (ec != std::errc{} || ptr != text.data() + text.size() || v == 0) return false;
    out = assets::AssetId{v};
    return true;
}

bool strip_prefix_ci(std::string_view text, std::string_view prefix, std::string_view& tail) noexcept {
    if (text.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        char a = text[i], b = prefix[i];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = static_cast<char>(b - 'A' + 'a');
        if (a != b) return false;
    }
    tail = text.substr(prefix.size());
    return true;
}

bool safe_rel_path(std::string_view raw, std::string& out, std::string& reason) {
    out.clear();
    reason.clear();
    if (raw.empty()) { reason = "empty path"; return false; }
    if (platform::is_absolute(raw)) { reason = "absolute path leaves project"; return false; }
    std::string folded, err;
    if (!platform::fold_relative(raw, folded, err) || folded.empty()) {
        reason = err.empty() ? "invalid relative path" : err;
        return false;
    }
    out = std::move(folded);
    return true;
}

std::string strip_assets_prefix(std::string_view rel) {
    std::string_view tail;
    if (strip_prefix_ci(rel, "assets/", tail) && !tail.empty()) return std::string(tail);
    return std::string(rel);
}

bool term_type_matches(text::TermType declared, LocalizedAssetKind expected) noexcept {
    if (declared == text::TermType::Object) return true;
    return declared == localized_asset_term_type(expected);
}

const assets::ManifestEntry* lookup_entry(const assets::Manifest& manifest, std::string_view raw, const assets::SubAsset** sub_out = nullptr) {
    if (sub_out != nullptr) *sub_out = nullptr;
    assets::AssetId id{};
    if (parse_hex_id(raw, id)) {
        const assets::AssetId resolved = manifest.resolve(id);
        if (const assets::ManifestEntry* e = manifest.find(resolved)) return e;
        if (const auto [owner, part] = manifest.find_part(resolved); owner != nullptr && part != nullptr) {
            if (sub_out != nullptr) *sub_out = part;
            return owner;
        }
    }
    std::string rel, reason;
    if (safe_rel_path(raw, rel, reason)) {
        const std::string stripped = strip_assets_prefix(rel);
        if (const assets::ManifestEntry* e = manifest.find_path(stripped)) return e;
        if (stripped != rel) if (const assets::ManifestEntry* e = manifest.find_path(rel)) return e;
    }
    if (const auto res = manifest.find_resources(raw); !res.empty()) return res.front();
    return nullptr;
}

bool manifest_kind_is(const assets::Database* db, const assets::ManifestEntry& e, assets::Kind kind, std::string& actual_label) {
    if (db != nullptr) {
        if (const auto rec = db->find(e.id); rec != nullptr) {
            actual_label = std::string(assets::kind_name(rec->kind));
            if (rec->kind == kind) return true;
            if (kind == assets::Kind::Other && is_video_ext(platform::extension(e.path))) return true;
            return false;
        }
    }
    actual_label = std::string(classify_extension(e.path));
    switch (kind) {
        case assets::Kind::Font: return is_font_ext(platform::extension(e.path));
        case assets::Kind::Texture: return is_image_ext(platform::extension(e.path));
        case assets::Kind::Audio: return is_audio_ext(platform::extension(e.path));
        case assets::Kind::Other: return is_video_ext(platform::extension(e.path));
        default: return false;
    }
}

}  // namespace

std::string_view localized_asset_kind_name(LocalizedAssetKind kind) noexcept {
    switch (kind) {
        case LocalizedAssetKind::Font: return "font";
        case LocalizedAssetKind::Sprite: return "sprite";
        case LocalizedAssetKind::Audio: return "audio";
        case LocalizedAssetKind::Video: return "video";
    }
    return "asset";
}

bool parse_localized_asset_kind(std::string_view name, LocalizedAssetKind& out) noexcept {
    const std::string low = lower_ascii(name);
    if (low == "font") { out = LocalizedAssetKind::Font; return true; }
    if (low == "sprite" || low == "image" || low == "texture") { out = LocalizedAssetKind::Sprite; return true; }
    if (low == "audio" || low == "audioclip" || low == "clip") { out = LocalizedAssetKind::Audio; return true; }
    if (low == "video" || low == "movie") { out = LocalizedAssetKind::Video; return true; }
    return false;
}

text::TermType localized_asset_term_type(LocalizedAssetKind kind) noexcept {
    switch (kind) {
        case LocalizedAssetKind::Font: return text::TermType::Font;
        case LocalizedAssetKind::Sprite: return text::TermType::Image;
        case LocalizedAssetKind::Audio: return text::TermType::Audio;
        case LocalizedAssetKind::Video: return text::TermType::Video;
    }
    return text::TermType::Object;
}

bool resolve_localized_asset_term(
    const text::LocalizationManager& manager,
    LocalizedAssetResolver& resolver,
    std::string_view term,
    LocalizedAssetKind kind,
    ResolvedLocalizedAsset& out,
    std::vector<std::string>* diagnostics_out,
    bool emit_diagnostics) {
    out = {};
    out.kind = kind;
    if (diagnostics_out != nullptr) diagnostics_out->clear();
    if (term.empty()) return false;

    const auto record_diag = [&](const std::string& msg) {
        if (diagnostics_out != nullptr) diagnostics_out->push_back(msg);
        if (emit_diagnostics) core::emit(core::Severity::Warning, "localization", msg);
    };

    std::vector<text::LocalizedAssetCandidate> candidates;
    if (!manager.asset_candidates(term, candidates)) {
        const std::string lang(manager.current_language());
        record_diag("localised " + std::string(localized_asset_kind_name(kind)) + " term '" + std::string(term) + "' [" + lang + "]: term has no asset entry");
        return false;
    }

    for (const text::LocalizedAssetCandidate& cand : candidates) {
        if (cand.has_definition && !term_type_matches(cand.declared_type, kind)) {
            record_diag("localised " + std::string(localized_asset_kind_name(kind)) + " term '" + std::string(term) + "' [" + cand.language + "]: wrong term type (" +
                        std::string(text::term_type_name(cand.declared_type)) + "), expected " + std::string(localized_asset_kind_name(kind)));
            continue;
        }
        ResolvedLocalizedAsset candidate_out;
        candidate_out.kind = kind;
        std::string reason;
        if (resolver.resolve(kind, cand.value, candidate_out, reason)) {
            candidate_out.kind = kind;
            candidate_out.language = cand.language;
            candidate_out.fallback = cand.fallback;
            out = std::move(candidate_out);
            return true;
        }
        record_diag("localised " + std::string(localized_asset_kind_name(kind)) + " term '" + std::string(term) + "' [" + cand.language + "] -> '" + cand.value + "': " +
                    (reason.empty() ? std::string("unresolved asset") : reason));
    }
    return false;
}

LocalizedAssetResolveStatus resolve_localized_asset_term_nonblocking(
    const text::LocalizationManager& manager,
    LocalizedAssetResolver& resolver,
    std::string_view term,
    LocalizedAssetKind kind,
    ResolvedLocalizedAsset& out,
    std::string* resolved_raw_out,
    std::string_view held_raw,
    bool* reused_held_out,
    std::vector<std::string>* diagnostics_out,
    bool emit_diagnostics) {
    out = {};
    out.kind = kind;
    if (resolved_raw_out != nullptr) resolved_raw_out->clear();
    if (reused_held_out != nullptr) *reused_held_out = false;
    if (diagnostics_out != nullptr) diagnostics_out->clear();
    if (term.empty()) return LocalizedAssetResolveStatus::Failed;

    const auto record_diag = [&](const std::string& msg) {
        if (diagnostics_out != nullptr) diagnostics_out->push_back(msg);
        if (emit_diagnostics) core::emit(core::Severity::Warning, "localization", msg);
    };

    std::vector<text::LocalizedAssetCandidate> candidates;
    if (!manager.asset_candidates(term, candidates)) {
        const std::string lang(manager.current_language());
        record_diag("localised " + std::string(localized_asset_kind_name(kind)) + " term '" + std::string(term) + "' [" + lang + "]: term has no asset entry");
        return LocalizedAssetResolveStatus::Failed;
    }

    for (const text::LocalizedAssetCandidate& cand : candidates) {
        if (cand.has_definition && !term_type_matches(cand.declared_type, kind)) {
            record_diag("localised " + std::string(localized_asset_kind_name(kind)) + " term '" + std::string(term) + "' [" + cand.language + "]: wrong term type (" +
                        std::string(text::term_type_name(cand.declared_type)) + "), expected " + std::string(localized_asset_kind_name(kind)));
            continue;
        }
        if (!held_raw.empty() && cand.value == held_raw) {
            out.kind = kind;
            out.language = cand.language;
            out.fallback = cand.fallback;
            if (resolved_raw_out != nullptr) *resolved_raw_out = cand.value;
            if (reused_held_out != nullptr) *reused_held_out = true;
            return LocalizedAssetResolveStatus::Ready;
        }
        ResolvedLocalizedAsset candidate_out;
        candidate_out.kind = kind;
        std::string reason;
        const LocalizedAssetResolveStatus status = resolver.resolve_nonblocking(kind, cand.value, candidate_out, reason);
        if (status == LocalizedAssetResolveStatus::Ready) {
            candidate_out.kind = kind;
            candidate_out.language = cand.language;
            candidate_out.fallback = cand.fallback;
            out = std::move(candidate_out);
            if (resolved_raw_out != nullptr) *resolved_raw_out = cand.value;
            return LocalizedAssetResolveStatus::Ready;
        }
        if (status == LocalizedAssetResolveStatus::Pending) return LocalizedAssetResolveStatus::Pending;
        record_diag("localised " + std::string(localized_asset_kind_name(kind)) + " term '" + std::string(term) + "' [" + cand.language + "] -> '" + cand.value + "': " +
                    (reason.empty() ? std::string("unresolved asset") : reason));
    }
    return LocalizedAssetResolveStatus::Failed;
}

struct ProjectLocalizedAssetResolver::AsyncFontState {
    struct CompletedFont {
        std::shared_ptr<const assets::Font> font;
        std::uint64_t bytes_hash = 0;
        std::size_t byte_count = 0;
        std::string error;
    };
    struct FallbackThread {
        platform::ThreadHandle handle{};
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::mutex mutex;
    std::unordered_set<std::uint64_t> in_flight;
    std::unordered_map<std::uint64_t, CompletedFont> completed;
    std::vector<FallbackThread> fallback_threads;
    std::atomic<std::uint64_t> completed_epoch{0};
};

namespace {
void run_font_load_work(const std::shared_ptr<ProjectLocalizedAssetResolver::AsyncFontState>& state, std::uint64_t asset_id, const std::string& file_path) {
    std::vector<std::uint8_t> bytes;
    std::string ferr;
    std::shared_ptr<const assets::Font> parsed;
    std::uint64_t hash = 0;
    std::size_t byte_count = 0;
    if (!platform::read_file(file_path, bytes) || bytes.empty()) {
        ferr = "cannot read asset file";
    } else {
        hash = core::xxh64(bytes.data(), bytes.size());
        byte_count = bytes.size();
        auto font = std::make_shared<assets::Font>();
        if (font->load(bytes, ferr)) parsed = std::move(font);
        else if (ferr.empty()) ferr = "invalid font bytes";
    }
    {
        std::lock_guard lock(state->mutex);
        state->in_flight.erase(asset_id);
        state->completed[asset_id] = ProjectLocalizedAssetResolver::AsyncFontState::CompletedFont{std::move(parsed), hash, byte_count, std::move(ferr)};
    }
    state->completed_epoch.fetch_add(1, std::memory_order_release);
}

struct FallbackFontTask {
    std::shared_ptr<ProjectLocalizedAssetResolver::AsyncFontState> state;
    std::uint64_t asset_id = 0;
    std::string file_path;
    std::shared_ptr<std::atomic<bool>> done;
};

void fallback_font_worker(void* raw) {
    auto* task = static_cast<FallbackFontTask*>(raw);
    run_font_load_work(task->state, task->asset_id, task->file_path);
    task->done->store(true, std::memory_order_release);
    delete task;
}
}  // namespace

ProjectLocalizedAssetResolver::ProjectLocalizedAssetResolver(assets::Database* db, std::string loose_root, std::shared_ptr<FontSet> fonts)
    : db_(db), loose_root_(std::move(loose_root)), fonts_(std::move(fonts)), async_(std::make_shared<AsyncFontState>()) {}

ProjectLocalizedAssetResolver::ProjectLocalizedAssetResolver(std::shared_ptr<const assets::Manifest> manifest, std::string project_root, std::string loose_root, std::shared_ptr<FontSet> fonts)
    : manifest_(std::move(manifest)), project_root_(std::move(project_root)), loose_root_(std::move(loose_root)), fonts_(std::move(fonts)), async_(std::make_shared<AsyncFontState>()) {}

ProjectLocalizedAssetResolver::~ProjectLocalizedAssetResolver() {
    if (!async_) return;
    std::vector<AsyncFontState::FallbackThread> remaining;
    {
        std::lock_guard lock(async_->mutex);
        remaining = std::move(async_->fallback_threads);
    }
    for (AsyncFontState::FallbackThread& t : remaining) {
        if (!t.handle.joinable) continue;
        const bool pending = t.done != nullptr && !t.done->load(std::memory_order_acquire);
        if (pending) {
            const core::LoadWait held("waiting for a localised font read during resolver teardown");
            platform::join_thread(t.handle);
        } else {
            platform::join_thread(t.handle);
        }
    }
}

std::shared_ptr<const assets::Manifest> ProjectLocalizedAssetResolver::current_manifest() const {
    if (db_ != nullptr) return db_->manifest_snapshot();
    return manifest_;
}

std::string ProjectLocalizedAssetResolver::current_project_root() const {
    if (db_ != nullptr) return std::string(db_->root());
    return project_root_;
}

std::string ProjectLocalizedAssetResolver::current_loose_root() const {
    if (!loose_root_.empty()) return loose_root_;
    if (const std::string configured = platform::configured_loose_data_path(); !configured.empty()) return configured;
    return current_project_root();
}

bool ProjectLocalizedAssetResolver::resolve_asset_file_path(const assets::ManifestEntry& entry, std::string& path_out, std::string& reason) const {
    path_out.clear();
    if (entry.missing) { reason = "asset is missing"; return false; }
    std::string rel, rel_err;
    if (!safe_rel_path(entry.path, rel, rel_err)) { reason = rel_err; return false; }
    const std::string root = current_project_root();
    if (root.empty()) { reason = "no project root"; return false; }
    const std::string joined = platform::join(platform::join(root, "assets"), rel);
    if (!platform::read_only_root(joined).empty()) {
        if (!platform::exists(joined)) { reason = "absent in built content"; return false; }
        path_out = joined;
        return true;
    }
    std::string full, err;
    if (db_ != nullptr) {
        full = db_->checked_file(rel);
        if (full.empty() || !platform::exists(full)) { reason = "absent on disk"; return false; }
    } else if (!platform::ResolvedRoot(root).inside("assets/" + rel, full, err) || !platform::exists(full)) {
        reason = err.empty() ? "absent on disk" : err;
        return false;
    }
    path_out = std::move(full);
    return true;
}

bool ProjectLocalizedAssetResolver::read_asset_bytes(const assets::ManifestEntry& entry, std::vector<std::uint8_t>& bytes, std::string& reason) const {
    bytes.clear();
    std::string path;
    if (!resolve_asset_file_path(entry, path, reason)) return false;
    if (!platform::read_file(path, bytes)) { reason = "cannot read asset file"; return false; }
    return true;
}

bool ProjectLocalizedAssetResolver::asset_source_exists(std::string_view rel_asset_path) const {
    std::string rel, err;
    if (!safe_rel_path(rel_asset_path, rel, err)) return false;
    const std::string root = current_project_root();
    if (root.empty()) return false;
    const std::string joined = platform::join(platform::join(root, "assets"), rel);
    if (!platform::read_only_root(joined).empty()) return platform::exists(joined);
    if (db_ != nullptr) {
        const std::string full = db_->checked_file(rel);
        return !full.empty() && platform::exists(full);
    }
    std::string full;
    return platform::ResolvedRoot(root).inside("assets/" + rel, full, err) && platform::exists(full);
}

bool ProjectLocalizedAssetResolver::clip_table_has(std::string_view rel_asset_path) const {
    return audio::clip_table_has(current_project_root(), rel_asset_path);
}

bool ProjectLocalizedAssetResolver::poll_pending_loads() {
    if (!async_) return false;
    std::vector<platform::ThreadHandle> finished;
    bool has_completed = false;
    {
        std::lock_guard lock(async_->mutex);
        auto& threads = async_->fallback_threads;
        for (auto it = threads.begin(); it != threads.end();) {
            if (it->done != nullptr && it->done->load(std::memory_order_acquire)) {
                finished.push_back(it->handle);
                it = threads.erase(it);
            } else {
                ++it;
            }
        }
        has_completed = !async_->completed.empty();
    }
    for (platform::ThreadHandle& h : finished) platform::join_thread(h);
    return has_completed;
}

std::uint64_t ProjectLocalizedAssetResolver::async_completion_epoch() const noexcept {
    return async_ ? async_->completed_epoch.load(std::memory_order_acquire) : 0;
}

bool ProjectLocalizedAssetResolver::has_pending_loads() const {
    if (!async_) return false;
    std::lock_guard lock(async_->mutex);
    return !async_->in_flight.empty();
}

void ProjectLocalizedAssetResolver::clear_async_cache() {
    if (!async_) return;
    std::vector<platform::ThreadHandle> finished;
    {
        std::lock_guard lock(async_->mutex);
        async_->completed.clear();
        auto& threads = async_->fallback_threads;
        for (auto it = threads.begin(); it != threads.end();) {
            if (it->done != nullptr && it->done->load(std::memory_order_acquire)) {
                finished.push_back(it->handle);
                it = threads.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (platform::ThreadHandle& h : finished) platform::join_thread(h);
}

LocalizedAssetResolveStatus ProjectLocalizedAssetResolver::resolve_nonblocking(LocalizedAssetKind kind, std::string_view raw, ResolvedLocalizedAsset& out, std::string& reason) {
    if (kind != LocalizedAssetKind::Font || !core::on_frame_thread()) {
        return resolve(kind, raw, out, reason) ? LocalizedAssetResolveStatus::Ready : LocalizedAssetResolveStatus::Failed;
    }
    out = {};
    out.kind = kind;
    reason.clear();
    if (raw.empty()) { reason = "empty asset reference"; return LocalizedAssetResolveStatus::Failed; }
    const std::shared_ptr<const assets::Manifest> m = current_manifest();
    if (m == nullptr) { reason = "no asset manifest"; return LocalizedAssetResolveStatus::Failed; }
    const assets::SubAsset* part = nullptr;
    const assets::ManifestEntry* e = lookup_entry(*m, raw, &part);
    if (e == nullptr || e->missing) { reason = "absent in asset store"; return LocalizedAssetResolveStatus::Failed; }
    if (part != nullptr) { reason = "wrong asset type (sub-asset " + part->name + "), expected font"; return LocalizedAssetResolveStatus::Failed; }
    std::string actual;
    if (!manifest_kind_is(db_, *e, assets::Kind::Font, actual)) {
        reason = "wrong asset type (" + actual + "), expected font";
        return LocalizedAssetResolveStatus::Failed;
    }
    const std::string family = "loc-font-" + e->id.str();
    if (fonts_ != nullptr) {
        const std::size_t existing = fonts_->hold_existing_font(family, 32.0f);
        if (existing != static_cast<std::size_t>(-1)) {
            out.asset_id = e->id.value;
            out.handle = static_cast<std::uint64_t>(existing) + 1u;
            out.value = family;
            return LocalizedAssetResolveStatus::Ready;
        }
    }
    if (async_) {
        bool found = false;
        AsyncFontState::CompletedFont done;
        {
            std::lock_guard lock(async_->mutex);
            if (const auto it = async_->completed.find(e->id.value); it != async_->completed.end()) {
                found = true;
                if (it->second.font != nullptr) {
                    done = std::move(it->second);
                    async_->completed.erase(it);
                } else {
                    done.error = it->second.error;
                }
            }
        }
        if (found) {
            if (done.font == nullptr) {
                reason = done.error.empty() ? "invalid font bytes" : "invalid font: " + done.error;
                return LocalizedAssetResolveStatus::Failed;
            }
            if (fonts_ != nullptr) {
                const std::size_t face = fonts_->hold_parsed_font(family, std::move(done.font), done.bytes_hash, done.byte_count, 32.0f);
                if (face == static_cast<std::size_t>(-1)) {
                    reason = "invalid font bytes";
                    return LocalizedAssetResolveStatus::Failed;
                }
                out.handle = static_cast<std::uint64_t>(face) + 1u;
            }
            out.asset_id = e->id.value;
            out.value = family;
            return LocalizedAssetResolveStatus::Ready;
        }
    }
    const bool run_async = core::on_frame_thread() || (fonts_ != nullptr && fonts_->clock() == GlyphClock::Wall && jobs::started());
    if (!run_async) {
        return resolve(kind, raw, out, reason) ? LocalizedAssetResolveStatus::Ready : LocalizedAssetResolveStatus::Failed;
    }
    std::string file_path;
    if (!resolve_asset_file_path(*e, file_path, reason)) return LocalizedAssetResolveStatus::Failed;
    if (fonts_ == nullptr) {
        out.asset_id = e->id.value;
        out.value = family;
        return LocalizedAssetResolveStatus::Ready;
    }
    if (!async_) async_ = std::make_shared<AsyncFontState>();
    bool start_now = false;
    {
        std::lock_guard lock(async_->mutex);
        start_now = async_->in_flight.insert(e->id.value).second;
    }
    if (start_now) {
        if (jobs::started()) {
            jobs::JobDesc d;
            d.name = "ui-loc-font-load";
            d.subsystem = "ui";
            d.background = true;
            d.fn = [state = async_, asset_id = e->id.value, path = std::move(file_path)] {
                run_font_load_work(state, asset_id, path);
            };
            jobs::run(std::move(d));
        } else {
            auto done = std::make_shared<std::atomic<bool>>(false);
            auto* task = new FallbackFontTask{async_, e->id.value, file_path, done};
            platform::ThreadHandle handle{};
            if (platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &fallback_font_worker, task, handle)) {
                std::lock_guard lock(async_->mutex);
                async_->fallback_threads.push_back(AsyncFontState::FallbackThread{handle, std::move(done)});
            } else {
                delete task;
                {
                    std::lock_guard lock(async_->mutex);
                    async_->in_flight.erase(e->id.value);
                }
                return resolve(kind, raw, out, reason) ? LocalizedAssetResolveStatus::Ready : LocalizedAssetResolveStatus::Failed;
            }
        }
    }
    return LocalizedAssetResolveStatus::Pending;
}

bool ProjectLocalizedAssetResolver::resolve(LocalizedAssetKind kind, std::string_view raw, ResolvedLocalizedAsset& out, std::string& reason) {
    out = {};
    out.kind = kind;
    reason.clear();
    if (raw.empty()) { reason = "empty asset reference"; return false; }

    const std::shared_ptr<const assets::Manifest> m = current_manifest();

    if (kind == LocalizedAssetKind::Font) {
        if (m == nullptr) { reason = "no asset manifest"; return false; }
        const assets::SubAsset* part = nullptr;
        const assets::ManifestEntry* e = lookup_entry(*m, raw, &part);
        if (e == nullptr || e->missing) { reason = "absent in asset store"; return false; }
        if (part != nullptr) { reason = "wrong asset type (sub-asset " + part->name + "), expected font"; return false; }
        std::string actual;
        if (!manifest_kind_is(db_, *e, assets::Kind::Font, actual)) {
            reason = "wrong asset type (" + actual + "), expected font";
            return false;
        }
        const std::string family = "loc-font-" + e->id.str();
        if (fonts_ != nullptr) {
            const std::size_t existing = fonts_->hold_existing_font(family, 32.0f);
            if (existing != static_cast<std::size_t>(-1)) {
                out.asset_id = e->id.value;
                out.handle = static_cast<std::uint64_t>(existing) + 1u;
                out.value = family;
                return true;
            }
        } else if (core::on_frame_thread()) {
            std::string path;
            if (!resolve_asset_file_path(*e, path, reason)) return false;
            out.asset_id = e->id.value;
            out.value = family;
            return true;
        }
        const core::LoadWait held("reading and parsing a localised font", e->path);
        std::vector<std::uint8_t> bytes;
        if (!read_asset_bytes(*e, bytes, reason)) return false;
        if (fonts_ != nullptr) {
            std::string ferr;
            const std::size_t face = fonts_->hold_font(family, bytes, 32.0f, ferr);
            if (face == static_cast<std::size_t>(-1)) {
                reason = ferr.empty() ? "invalid font bytes" : "invalid font: " + ferr;
                return false;
            }
            out.handle = static_cast<std::uint64_t>(face) + 1u;
        } else {
            assets::Font parsed;
            std::string ferr;
            if (!parsed.load(bytes, ferr)) {
                reason = ferr.empty() ? "invalid font bytes" : "invalid font: " + ferr;
                return false;
            }
        }
        out.asset_id = e->id.value;
        out.value = family;
        return true;
    }

    if (kind == LocalizedAssetKind::Sprite) {
        if (m == nullptr) { reason = "no asset manifest"; return false; }
        std::string_view spec = raw;
        const bool had_sprite_prefix = strip_prefix_ci(raw, "sprite:", spec);
        if (db_ != nullptr) {
            const assets::AssetId sid = assets::find_sprite(*db_, spec);
            assets::SpriteInfo info{};
            if (sid.valid() && assets::read_sprite(*db_, sid, info)) {
                out.asset_id = info.id.value;
                out.value = "sprite:" + info.id.str();
                return true;
            }
        }
        // Handle explicit sprite:<path>#<name> in manifest-only (built game) mode.
        if (const std::size_t hash = spec.find('#'); hash != std::string_view::npos) {
            const std::string_view path_part = spec.substr(0, hash);
            const std::string_view name_part = spec.substr(hash + 1);
            const assets::ManifestEntry* e = lookup_entry(*m, path_part);
            if (e == nullptr || e->missing) { reason = "absent in asset store"; return false; }
            std::string actual;
            if (!manifest_kind_is(db_, *e, assets::Kind::Texture, actual)) {
                reason = "wrong asset type (" + actual + "), expected sprite";
                return false;
            }
            const std::string wanted = assets::sprite_subasset_name(name_part);
            for (const assets::SubAsset& sa : e->subassets) {
                if (sa.name == wanted) {
                    if (!asset_source_exists(e->path)) { reason = "sprite texture source absent"; return false; }
                    out.asset_id = sa.id.value;
                    out.value = "sprite:" + sa.id.str();
                    return true;
                }
            }
            reason = "absent sprite '" + std::string(name_part) + "' in " + e->path;
            return false;
        }
        const assets::SubAsset* part = nullptr;
        const assets::ManifestEntry* e = lookup_entry(*m, spec, &part);
        if (e == nullptr || e->missing) { reason = "absent in asset store"; return false; }
        std::string actual;
        if (!manifest_kind_is(db_, *e, assets::Kind::Texture, actual)) {
            reason = "wrong asset type (" + actual + "), expected sprite";
            return false;
        }
        if (part != nullptr) {
            if (!part->name.starts_with("sprite:")) {
                reason = "wrong asset type (" + part->name + "), expected sprite";
                return false;
            }
            if (!asset_source_exists(e->path)) { reason = "sprite texture source absent"; return false; }
            out.asset_id = part->id.value;
            out.value = "sprite:" + part->id.str();
            return true;
        }
        if (!asset_source_exists(e->path)) { reason = "texture source absent"; return false; }
        const bool single_sprite = assets::sprite_mode_of(&e->settings) == assets::SpriteMode::Single;
        if (had_sprite_prefix && !single_sprite && e->subassets.empty()) {
            reason = "texture " + e->path + " is not in sprite mode";
            return false;
        }
        out.asset_id = e->id.value;
        out.value = (had_sprite_prefix || single_sprite) ? ("sprite:" + e->id.str()) : ("jage-texture:" + e->id.str());
        return true;
    }

    if (kind == LocalizedAssetKind::Audio) {
        if (m == nullptr) { reason = "no asset manifest"; return false; }
        const assets::SubAsset* part = nullptr;
        const assets::ManifestEntry* e = lookup_entry(*m, raw, &part);
        if (e == nullptr || e->missing) { reason = "absent in asset store"; return false; }
        if (part != nullptr) { reason = "wrong asset type (sub-asset " + part->name + "), expected audio"; return false; }
        std::string actual;
        if (!manifest_kind_is(db_, *e, assets::Kind::Audio, actual)) {
            reason = "wrong asset type (" + actual + "), expected audio";
            return false;
        }
        if (!asset_source_exists(e->path) && !clip_table_has(e->path)) {
            reason = "audio clip file absent";
            return false;
        }
        out.asset_id = e->id.value;
        out.value = e->path;
        return true;
    }

    // Video: asset-store entry under assets/ or loose movie file under loose_root / project_root.
    if (m != nullptr) {
        const assets::SubAsset* part = nullptr;
        if (const assets::ManifestEntry* e = lookup_entry(*m, raw, &part); e != nullptr && !e->missing) {
            if (part != nullptr) { reason = "wrong asset type (sub-asset " + part->name + "), expected video"; return false; }
            if (!is_video_ext(platform::extension(e->path))) {
                std::string actual;
                (void)manifest_kind_is(db_, *e, assets::Kind::Other, actual);
                reason = "wrong asset type (" + actual + "), expected video";
                return false;
            }
            if (!asset_source_exists(e->path)) { reason = "video asset file absent"; return false; }
            out.asset_id = e->id.value;
            out.value = "assets/" + e->path;
            return true;
        }
    }
    std::string rel, rel_err;
    if (!safe_rel_path(raw, rel, rel_err)) { reason = rel_err; return false; }
    const std::string loose = current_loose_root();
    const std::string proj = current_project_root();
    auto probe_root = [&](const std::string& root) -> bool {
        if (root.empty()) return false;
        const std::string joined = platform::join(root, rel);
        if (!platform::read_only_root(joined).empty()) return platform::exists(joined);
        std::string full, err;
        return platform::ResolvedRoot(root).inside(rel, full, err) && platform::exists(full);
    };
    if (probe_root(loose) || (!proj.empty() && proj != loose && probe_root(proj))) {
        if (!is_video_ext(platform::extension(rel))) {
            reason = "wrong asset type (" + std::string(classify_extension(rel)) + "), expected video";
            return false;
        }
        out.asset_id = 0;
        out.value = rel;
        return true;
    }
    reason = "absent in asset store and loose data root";
    return false;
}

void ProjectLocalizedAssetResolver::release(LocalizedAssetKind kind, std::uint64_t handle) {
    if (handle == 0) return;
    if (kind == LocalizedAssetKind::Font && fonts_ != nullptr) {
        (void)fonts_->release_font(static_cast<std::size_t>(handle - 1u));
    }
}

}  // namespace jage::ui
