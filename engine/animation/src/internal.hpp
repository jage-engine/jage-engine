#pragma once
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "jage/animation/clip.hpp"
#include "jage/animation/motion_matching.hpp"
#include "jage/animation/parts.hpp"
#include "jage/animation/skeleton.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/assets/assets.hpp"
#include "jage/assets/model.hpp"
#include "jage/core/json.hpp"
#include "jage/core/lifetime.hpp"
#include "jage/core/sha256.hpp"

namespace jage::animation::detail {

[[nodiscard]] bool is_fbx_source(std::span<const std::uint8_t> bytes) noexcept;  // binary or ASCII FBX by its magic
[[nodiscard]] const PartCatalog* load_catalog(std::uint64_t id, std::string& error);
void store_catalog(std::uint64_t id, const PartCatalog& catalog);

// What a file held when it was read; the asset database's rule says whether it still does (manual 10, "Watched folder").
struct FileStamp {
    std::string file;
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0;
    bool settled = false;
    core::Sha256 hash;
    bool absent = false;  // a settings file that was not there
    std::int64_t changed_ns = 0;
};
// A model's source and the files its loader reads beside it, by their SHA-256, with the entry's import settings.
struct ModelInputs {
    core::Sha256 source;
    std::vector<std::pair<std::string, core::Sha256>> beside;
    core::Sha256 digest;  // the source, the files beside it and the import settings of its folders and its entry
    assets::ModelImportSettings settings;
    std::string settings_text;
    std::shared_ptr<const assets::Model> rig;  // a built game's model: its nodes, skins and names, no geometry and no curves
};
// A project's model files as they were read last, for every reader of the project: one reads, hashes and parses a file, the others wait for it.
class ModelFiles {
public:
    struct File {
        std::mutex reading;
        std::vector<FileStamp> stamps;
        std::shared_ptr<const ModelInputs> inputs;
        std::shared_ptr<const assets::Model> model;
        core::Sha256 model_of;  // the digest of the inputs it was loaded from
    };
    [[nodiscard]] std::shared_ptr<File> of(const std::string& path);

private:
    std::mutex mutex_;
    std::map<std::string, std::shared_ptr<File>> files_;
};

// A project's animation assets by id: JSON documents, clips (compressed through the derivation cache), skins' joint names.
class ProjectAssets {
public:
    // `files`: the model files another reader of the same manifest shares; without them it keeps its own.
    explicit ProjectAssets(std::string folder, std::shared_ptr<ModelFiles> files = nullptr);
    // While it lives, the first ask for a model looks at its files and the next ones take its answer, and the source read last stays for the parse.
    class Ask {
    public:
        explicit Ask(ProjectAssets* assets) noexcept : assets_(assets) { if (assets_ != nullptr && assets_->asking_++ == 0) ++assets_->ask_; }
        ~Ask() { if (assets_ != nullptr && --assets_->asking_ == 0) assets_->fresh_ = {}; }
        Ask(const Ask&) = delete;
        Ask& operator=(const Ask&) = delete;

    private:
        ProjectAssets* assets_;
    };
    [[nodiscard]] bool opened() const noexcept { return opened_; }
    // A built game's manifest parts its mount answers since the last call (chapter 28, "Sealed parts"); true when a pack was new.
    bool take_parts();
    [[nodiscard]] std::string assets_dir() const;
    // assets::project_file below this project for one file call.
    [[nodiscard]] bool file(std::string_view path, std::string& full, std::string& error) const;
    [[nodiscard]] const platform::ResolvedRoot& root() const noexcept { return root_; }
    [[nodiscard]] bool json(std::uint64_t id, core::json::Value& out, std::string& error) const;
    [[nodiscard]] bool clip(std::uint64_t id, Clip& out, std::string& error, std::string* derived_file = nullptr);
    // every take of a model as its import makes it: what play samples
    [[nodiscard]] bool clips(const std::string& path, std::vector<Clip>& out, Skeleton* rig, std::string& error);
    // one take of a model by its name, a clip document with none
    [[nodiscard]] bool take(const std::string& path, const std::string& name, Clip& out, std::string& error);
    // a model's rig as a package holds it, through the derivation cache
    [[nodiscard]] bool rig(const std::string& path, std::string& derived_file, std::string& error);
    [[nodiscard]] bool pose_database(std::uint64_t id, PoseDatabase& out, std::string& error, std::string* derived_file = nullptr);
    [[nodiscard]] std::uint64_t derivation_misses() const noexcept { return cache_.misses(); }
    [[nodiscard]] std::string describe(std::uint64_t id) const;  // "<path> <sub-asset name>" for messages
    [[nodiscard]] const std::string* path_of(std::uint64_t id) const JAGE_LIFETIMEBOUND;  // the file of an asset or a sub-asset, nullptr for one the project has not
    [[nodiscard]] bool skin(std::uint64_t mesh, std::vector<std::string>& joints, std::string& error);
    [[nodiscard]] bool clip_rig(std::uint64_t clip, Skeleton& out, std::string& error);  // the skeleton of the model a clip comes from
    // the model as its import makes it: the source with the manifest entry's import settings applied
    const assets::Model* model(const std::string& path, std::string& error) JAGE_LIFETIMEBOUND;
    [[nodiscard]] std::uint64_t files_checked() const noexcept { return files_checked_; }  // files a kept model's asks read again

private:
    const assets::ManifestEntry* entry(std::uint64_t id, std::string_view prefix, std::string& sub) const JAGE_LIFETIMEBOUND;
    struct Source { core::Sha256 hash; std::vector<std::uint8_t> bytes; };
    struct Seen {
        std::uint64_t ask = 0;
        std::shared_ptr<const ModelInputs> inputs;
        std::shared_ptr<const assets::Model> model;
        core::Sha256 model_of;
    };
    [[nodiscard]] bool still(std::vector<FileStamp>& stamps);
    [[nodiscard]] std::shared_ptr<const ModelInputs> model_inputs(const std::string& path, std::string& error);
    [[nodiscard]] bool read_inputs(const std::string& path, ModelInputs& out, std::vector<FileStamp>& stamps, std::string& error);
    [[nodiscard]] bool baked_rig(const std::string& path, ModelInputs& out, std::vector<FileStamp>& stamps, std::string& error) const;
    const assets::Model* model(const std::string& path, const ModelInputs& in, std::string& error) JAGE_LIFETIMEBOUND;
    [[nodiscard]] bool derived_clip(const std::string& path, const std::string& name, const ModelInputs& in, std::span<const std::uint8_t> document, Clip& out, std::string& error, std::string* derived_file);
    [[nodiscard]] bool document_clip(const std::string& path, Clip& out, std::string& error, std::string* derived_file);
    std::string folder_;
    platform::ResolvedRoot root_;
    assets::Manifest manifest_;
    assets::DerivationCache cache_;
    std::uint64_t files_checked_ = 0;
    std::shared_ptr<ModelFiles> files_;
    std::map<std::string, Seen> seen_;  // by path, what this reader was answered last
    Source fresh_;                      // the source this ask read, until its model is loaded
    std::uint64_t ask_ = 0;
    int asking_ = 0;
    bool opened_ = false;
    std::vector<std::string> parts_;
    std::uint64_t parts_revision_ = ~std::uint64_t{0};
};

}  // namespace jage::animation::detail
