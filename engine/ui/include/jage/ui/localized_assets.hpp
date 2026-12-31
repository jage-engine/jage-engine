#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/text/localization.hpp"

namespace jage::ui {

class FontSet;

enum class LocalizedAssetKind : std::uint8_t { Font = 0, Sprite = 1, Audio = 2, Video = 3 };
enum class LocalizedAssetResolveStatus : std::uint8_t { Failed = 0, Ready = 1, Pending = 2 };

[[nodiscard]] std::string_view localized_asset_kind_name(LocalizedAssetKind kind) noexcept;
[[nodiscard]] bool parse_localized_asset_kind(std::string_view name, LocalizedAssetKind& out) noexcept;
[[nodiscard]] text::TermType localized_asset_term_type(LocalizedAssetKind kind) noexcept;

struct ResolvedLocalizedAsset {
    LocalizedAssetKind kind = LocalizedAssetKind::Sprite;
    std::uint64_t asset_id = 0;
    std::uint64_t handle = 0;
    std::string value;
    std::string language;
    bool fallback = false;
    [[nodiscard]] bool valid() const noexcept { return !value.empty() || asset_id != 0 || handle != 0; }
};

class LocalizedAssetResolver {
public:
    virtual ~LocalizedAssetResolver() = default;
    // Resolves one raw reference (asset id, project path, sprite spec or resource key) against the asset store.
    [[nodiscard]] virtual bool resolve(LocalizedAssetKind kind, std::string_view raw, ResolvedLocalizedAsset& out, std::string& reason) = 0;
    // Frame-safe resolve: returns Pending while a background font read/parse runs so callers keep their previous asset.
    [[nodiscard]] virtual LocalizedAssetResolveStatus resolve_nonblocking(LocalizedAssetKind kind, std::string_view raw, ResolvedLocalizedAsset& out, std::string& reason) {
        return resolve(kind, raw, out, reason) ? LocalizedAssetResolveStatus::Ready : LocalizedAssetResolveStatus::Failed;
    }
    // Reaps finished background helper threads and reports whether any background asset load completed.
    [[nodiscard]] virtual bool poll_pending_loads() { return false; }
    // Monotonic counter incremented whenever a background asset load finishes.
    [[nodiscard]] virtual std::uint64_t async_completion_epoch() const noexcept { return 0; }
    // True while at least one background asset load is still running.
    [[nodiscard]] virtual bool has_pending_loads() const { return false; }
    // Releases a runtime handle acquired by resolve (font face, audio clip, etc.); safe on handle == 0.
    virtual void release(LocalizedAssetKind kind, std::uint64_t handle) { (void)kind; (void)handle; }
};

// Resolves a LocalizedAsset term across sources and the language fallback chain, emitting Warning diagnostics on absent or wrong-type assets.
[[nodiscard]] bool resolve_localized_asset_term(
    const text::LocalizationManager& manager,
    LocalizedAssetResolver& resolver,
    std::string_view term,
    LocalizedAssetKind kind,
    ResolvedLocalizedAsset& out,
    std::vector<std::string>* diagnostics_out = nullptr,
    bool emit_diagnostics = true);

// Non-blocking twin of resolve_localized_asset_term; skips re-resolving when the winning raw reference matches `held_raw`.
[[nodiscard]] LocalizedAssetResolveStatus resolve_localized_asset_term_nonblocking(
    const text::LocalizationManager& manager,
    LocalizedAssetResolver& resolver,
    std::string_view term,
    LocalizedAssetKind kind,
    ResolvedLocalizedAsset& out,
    std::string* resolved_raw_out = nullptr,
    std::string_view held_raw = {},
    bool* reused_held_out = nullptr,
    std::vector<std::string>* diagnostics_out = nullptr,
    bool emit_diagnostics = true);

// Asset-store resolver over a live assets::Database or a built game's read-only manifest, project root and loose data root.
class ProjectLocalizedAssetResolver : public LocalizedAssetResolver {
public:
    ProjectLocalizedAssetResolver(assets::Database* db, std::string loose_root = {}, std::shared_ptr<FontSet> fonts = {});
    ProjectLocalizedAssetResolver(std::shared_ptr<const assets::Manifest> manifest, std::string project_root, std::string loose_root = {}, std::shared_ptr<FontSet> fonts = {});
    ~ProjectLocalizedAssetResolver() override;

    void set_fonts(std::shared_ptr<FontSet> fonts) { fonts_ = std::move(fonts); }
    [[nodiscard]] bool resolve(LocalizedAssetKind kind, std::string_view raw, ResolvedLocalizedAsset& out, std::string& reason) override;
    [[nodiscard]] LocalizedAssetResolveStatus resolve_nonblocking(LocalizedAssetKind kind, std::string_view raw, ResolvedLocalizedAsset& out, std::string& reason) override;
    [[nodiscard]] bool poll_pending_loads() override;
    [[nodiscard]] std::uint64_t async_completion_epoch() const noexcept override;
    [[nodiscard]] bool has_pending_loads() const override;
    void clear_async_cache();
    void release(LocalizedAssetKind kind, std::uint64_t handle) override;
    struct AsyncFontState;

protected:
    [[nodiscard]] std::shared_ptr<const assets::Manifest> current_manifest() const;
    [[nodiscard]] std::string current_project_root() const;
    [[nodiscard]] std::string current_loose_root() const;
    [[nodiscard]] bool resolve_asset_file_path(const assets::ManifestEntry& entry, std::string& path_out, std::string& reason) const;
    [[nodiscard]] bool read_asset_bytes(const assets::ManifestEntry& entry, std::vector<std::uint8_t>& bytes, std::string& reason) const;
    [[nodiscard]] bool asset_source_exists(std::string_view rel_asset_path) const;
    [[nodiscard]] bool clip_table_has(std::string_view rel_asset_path) const;

    assets::Database* db_ = nullptr;
    std::shared_ptr<const assets::Manifest> manifest_;
    std::string project_root_;
    std::string loose_root_;
    std::shared_ptr<FontSet> fonts_;
    std::shared_ptr<AsyncFontState> async_;
};

}  // namespace jage::ui
