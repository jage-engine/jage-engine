// The project's animation assets from its manifest and source files, through the derivation cache, without the asset
// database (whose importers need the renderer's formats): the server profile runs tier A from the same files.
#include "internal.hpp"
#include "movement_run.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <map>

#include "jage/animation/clip.hpp"
#include "jage/animation/clip_solve.hpp"
#include "jage/animation/skeleton.hpp"
#include "jage/animation/tools.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/sha256.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/assets/source_stamp.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"

namespace jage::animation::detail {

namespace {
std::atomic<std::uint64_t> g_clip_compressions{0}, g_sources_read{0}, g_sources_parsed{0};
}  // namespace

std::shared_ptr<ModelFiles::File> ModelFiles::of(const std::string& path) {
    const std::lock_guard lock(mutex_);
    std::shared_ptr<File>& file = files_[path];
    if (file == nullptr) file = std::make_shared<File>();
    return file;
}

ProjectAssets::ProjectAssets(std::string folder, std::shared_ptr<ModelFiles> files)
    : folder_(std::move(folder)), root_(folder_), cache_(platform::join(platform::join(folder_, "cache"), "derived")), files_(files != nullptr ? std::move(files) : std::make_shared<ModelFiles>()) {
    std::string manifest, error;
    opened_ = assets::manifest_file(root_, manifest, error) && manifest_.load(manifest);
    (void)take_parts();
}

bool ProjectAssets::take_parts() {
    if (!opened_ || platform::read_only_root(folder_).empty()) return false;
    const std::uint64_t revision = platform::mount_revision(folder_);
    if (revision == parts_revision_) return false;
    parts_revision_ = revision;
    const std::size_t had = parts_.size();
    if (std::string error; !assets::add_manifest_parts(folder_, manifest_, parts_, error)) core::emit(core::Severity::Error, "animation", error);
    return parts_.size() > had;
}

std::string ProjectAssets::assets_dir() const { return platform::join(folder_, "assets"); }
namespace {
// Whether a file's time lies far enough behind its volume's clock that an equal size and time mean equal bytes; the clock is read once.
class StampClock {
public:
    explicit StampClock(const std::string& folder) : folder_(folder), read_only_(!platform::read_only_root(folder).empty()), wall_(platform::wall_ns()) {}
    [[nodiscard]] bool read_only() const noexcept { return read_only_; }
    [[nodiscard]] bool settles(std::int64_t stamp) {
        if (read_only_ || !assets::stamp_settles(stamp, wall_)) return false;
        if (!tried_) { tried_ = true; have_ = assets::volume_clock_ns(platform::join(folder_, "cache"), clock_); }
        return have_ && assets::stamp_settles(stamp, clock_);
    }

private:
    std::string folder_;
    bool read_only_ = false, tried_ = false, have_ = false;
    std::int64_t wall_ = 0, clock_ = 0;
};
}  // namespace

bool ProjectAssets::file(std::string_view path, std::string& full, std::string& error) const { return assets::project_file(root_, path, full, error); }

// an id's entry, or the entry whose sub-asset (`clip:<name>`, `mesh:<name>`) it is
const assets::ManifestEntry* ProjectAssets::entry(std::uint64_t id, std::string_view prefix, std::string& sub) const JAGE_LIFETIMEBOUND {
    sub.clear();
    id = manifest_.resolve(assets::AssetId{id}).value;  // a sub-asset a re-import renamed, by its old id
    if (const assets::ManifestEntry* e = manifest_.find(assets::AssetId{id})) return e;
    for (const assets::ManifestEntry& e : manifest_.entries())
        for (const assets::SubAsset& s : e.subassets) if (s.id.value == id && s.name.starts_with(prefix)) { sub = s.name.substr(prefix.size()); return &e; }
    return nullptr;
}

bool ProjectAssets::json(std::uint64_t id, core::json::Value& out, std::string& error) const {
    std::string sub;
    const assets::ManifestEntry* e = opened_ ? entry(id, "", sub) : nullptr;
    if (e == nullptr) {
        error = (id == 0 ? std::string("no asset: what it was looked up by") : "asset " + detail::asset_text(id)) + " is not in the project's manifest (`jage assets scan` registers new files)";
        return false;
    }
    std::string file_path;
    if (!file(e->path, file_path, error)) return false;
    return load_json_file(file_path, out, error);
}

namespace {
std::unique_lock<std::mutex> lock_to_read(ModelFiles::File& file, const std::string& path) {
    std::unique_lock lock(file.reading, std::try_to_lock);
    if (lock.owns_lock()) return lock;
    const core::LoadWait held("a model file another thread reads", path);
    lock.lock();
    return lock;
}
bool read_source(const std::string& file, std::vector<std::uint8_t>& bytes) {
    g_sources_read.fetch_add(1, std::memory_order_relaxed);
    return platform::read_file(file, bytes);
}
}  // namespace

// Whether every file is what its stamp saw; an unsure one is read, and settles once its time has passed.
bool ProjectAssets::still(std::vector<FileStamp>& stamps) {
    StampClock clock(folder_);
    for (FileStamp& st : stamps) {
        platform::FileInfo fi;
        const bool there = platform::stat_with_change_time(st.file, fi);
        if (st.absent && !there) continue;
        if (st.absent || !there) return false;
        const assets::StampVerdict verdict = assets::stamp_verdict(fi, st.size, st.modified_ns, st.settled || clock.read_only(), st.changed_ns);
        if (verdict == assets::StampVerdict::Same) continue;
        if (verdict == assets::StampVerdict::Differs) return false;
        std::vector<std::uint8_t> bytes;
        ++files_checked_;
        if (!read_source(st.file, bytes) || core::sha256(bytes) != st.hash) return false;
        st.changed_ns = fi.changed_ns;
        st.settled = clock.settles(st.modified_ns);  // the next ask trusts the stamp instead of reading the file
        if (&st == &stamps.front()) fresh_ = Source{st.hash, std::move(bytes)};
    }
    return true;
}

std::shared_ptr<const ModelInputs> ProjectAssets::model_inputs(const std::string& path, std::string& error) {
    Seen& seen = seen_[path];
    if (asking_ != 0 && seen.ask == ask_ && seen.inputs != nullptr) return seen.inputs;
    const std::shared_ptr<ModelFiles::File> file = files_->of(path);
    const std::unique_lock reading = lock_to_read(*file, path);
    if (file->inputs == nullptr || !still(file->stamps)) {
        file->inputs = nullptr;
        auto in = std::make_shared<ModelInputs>();
        if (!read_inputs(path, *in, file->stamps, error)) return nullptr;
        file->inputs = std::move(in);
    }
    seen.ask = ask_;
    seen.inputs = file->inputs;
    return seen.inputs;
}

namespace {
constexpr std::string_view kRigMagic = "JAGERIG1";

void put_u32(std::vector<std::uint8_t>& out, std::size_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }

// The hashes the keys of a model's takes are made of, then the model without its geometry, its images and its takes' curves.
std::vector<std::uint8_t> write_rig(const ModelInputs& in, const assets::Model& m) {
    std::vector<std::uint8_t> out(kRigMagic.begin(), kRigMagic.end());
    out.insert(out.end(), in.source.bytes.begin(), in.source.bytes.end());
    put_u32(out, in.beside.size());
    for (const auto& [name, hash] : in.beside) {
        put_u32(out, name.size());
        out.insert(out.end(), name.begin(), name.end());
        out.insert(out.end(), hash.bytes.begin(), hash.bytes.end());
    }
    assets::Model rig;
    rig.nodes = m.nodes;
    rig.roots = m.roots;
    rig.skins = m.skins;
    for (const assets::MeshData& mesh : m.meshes) rig.meshes.push_back(assets::MeshData{mesh.name, std::vector<assets::MeshPrimitive>(mesh.primitives.empty() ? 0 : 1)});
    for (const assets::ClipData& c : m.clips) {
        assets::ClipData& take = rig.clips.emplace_back();
        take.name = c.name;
        take.duration = c.duration;
    }
    const std::vector<std::uint8_t> model = assets::serialize_model(rig);
    out.insert(out.end(), model.begin(), model.end());
    return out;
}

bool read_rig(std::span<const std::uint8_t> bytes, ModelInputs& out) {
    std::size_t at = kRigMagic.size();
    if (bytes.size() < at || std::memcmp(bytes.data(), kRigMagic.data(), at) != 0) return false;
    const auto take = [&](void* to, std::size_t n) {
        if (n > bytes.size() - at) return false;
        if (n != 0) std::memcpy(to, bytes.data() + at, n);
        at += n;
        return true;
    };
    const auto count = [&](std::size_t& n) {
        std::uint8_t b[4];
        if (!take(b, 4)) return false;
        n = std::size_t{b[0]} | std::size_t{b[1]} << 8 | std::size_t{b[2]} << 16 | std::size_t{b[3]} << 24;
        return n <= bytes.size() - at;
    };
    std::size_t files = 0;
    if (!take(out.source.bytes.data(), out.source.bytes.size()) || !count(files)) return false;
    for (std::size_t i = 0; i < files; ++i) {
        std::size_t n = 0;
        if (!count(n)) return false;
        auto& [name, hash] = out.beside.emplace_back();
        name.resize(n);
        if (!take(name.data(), n) || !take(hash.bytes.data(), hash.bytes.size())) return false;
    }
    auto model = std::make_shared<assets::Model>();
    if (!assets::deserialize_model(bytes.subspan(at), *model)) return false;
    out.rig = std::move(model);
    return true;
}
}  // namespace

// A package's rig of the model; true without `out.rig` where the folder holds none and the source answers.
bool ProjectAssets::baked_rig(const std::string& path, ModelInputs& out, std::vector<FileStamp>& stamps, std::string& error) const {
    const assets::ManifestEntry* e = opened_ && !platform::read_only_root(folder_).empty() ? manifest_.find_path(path) : nullptr;
    if (e == nullptr) return true;
    const std::string full = platform::join(folder_, model_rig_path(e->id.value));
    platform::FileInfo fi;
    if (!platform::stat_with_change_time(full, fi)) return true;
    std::vector<std::uint8_t> bytes;
    if (!platform::read_file(full, bytes) || !read_rig(bytes, out)) { error = "the package's rig of " + path + " is unreadable"; return false; }
    stamps.push_back(FileStamp{full, fi.size, fi.modified_ns, true, core::sha256(bytes), false, fi.changed_ns});
    return true;
}

bool ProjectAssets::rig(const std::string& path, std::string& derived_file, std::string& error) {
    const Ask ask(this);
    const std::shared_ptr<const ModelInputs> in = model_inputs(path, error);
    if (in == nullptr) return false;
    assets::DerivationKey key;
    key.input("inputs", in->digest);
    key.input("encoder", "jage-model-rig");
    key.input("version", std::uint64_t{1});
    key.input("importer", static_cast<std::uint64_t>(assets::kModelImporterVersion));
    const core::Sha256 derivation = key.finish();
    derived_file = cache_.path_of(derivation);
    std::vector<std::uint8_t> bytes;
    const bool ok = cache_.derive(derivation, [&](std::vector<std::uint8_t>& produced) {
        const assets::Model* m = model(path, *in, error);
        if (m != nullptr) produced = write_rig(*in, *m);
        return m != nullptr;
    }, bytes);
    ModelInputs back;
    if (ok && read_rig(bytes, back)) return true;
    if (error.empty()) error = "the rig of " + path + " does not derive";
    return false;
}

bool ProjectAssets::read_inputs(const std::string& path, ModelInputs& out, std::vector<FileStamp>& stamps, std::string& error) {
    stamps.clear();
    StampClock clock(folder_);
    const auto read_and_stamp = [&](const std::string& full, std::vector<std::uint8_t>& bytes, core::Sha256& hash) {
        platform::FileInfo fi;
        if (!platform::stat_with_change_time(full, fi) || !read_source(full, bytes)) return false;
        hash = core::sha256(bytes);
        const bool settled = bytes.size() == fi.size && clock.settles(fi.modified_ns);
        stamps.push_back(FileStamp{full, fi.size, fi.modified_ns, settled, hash, false, fi.changed_ns});
        return true;
    };
    fresh_ = {};
    if (!baked_rig(path, out, stamps, error)) return false;
    std::string source;
    if (out.rig == nullptr) {
        if (!file(path, source, error)) return false;
        if (!read_and_stamp(source, fresh_.bytes, fresh_.hash)) { error = "cannot read " + path; return false; }
        out.source = fresh_.hash;
        // a glTF's buffers, as its loader picks them; an FBX reads nothing beside it, an OBJ no file that holds a skeleton or a clip
        std::vector<std::string> files;
        if (!is_fbx_source(fresh_.bytes) && !assets::is_obj_path(path) && !assets::gltf_buffer_files(fresh_.bytes, files, error)) { error = path + ": " + error; return false; }
        const std::string_view dir = platform::parent_path(path);
        for (const std::string& f : files) {
            std::vector<std::uint8_t> bytes;
            std::string beside;
            core::Sha256 buf_hash;
            if (!file(dir.empty() ? f : std::string(dir) + "/" + f, beside, error)) { error = f + " beside " + path + ": " + error; return false; }
            if (!read_and_stamp(beside, bytes, buf_hash)) { error = "cannot read " + f + " beside " + path; return false; }
            out.beside.emplace_back(f, buf_hash);
        }
    }
    core::Sha256Stream all;
    const auto add = [&all](const core::Sha256& hash) { all.update(std::span<const std::uint8_t>(hash.bytes.data(), hash.bytes.size())); };
    add(out.source);
    for (const auto& [name, hash] : out.beside) { all.update(std::string_view(name)); add(hash); }
    // the import settings of the folders and of the entry change what the import makes of the same bytes
    std::vector<FileStamp> folder_files;
    for (const std::string& f : assets::model_settings_files(path)) {
        FileStamp st;
        platform::FileInfo fi;
        if (!file(f, st.file, error)) { error = f + ": " + error; return false; }
        st.absent = !platform::stat_with_change_time(st.file, fi);
        if (!st.absent) { st.size = fi.size; st.modified_ns = fi.modified_ns; st.changed_ns = fi.changed_ns; st.settled = clock.settles(fi.modified_ns); }
        folder_files.push_back(std::move(st));
    }
    const assets::ManifestEntry* e = opened_ ? manifest_.find_path(path) : nullptr;
    std::vector<assets::DependencyObservation> read;
    if (!assets::resolve_model_import_settings(assets_dir(), path, e != nullptr ? &e->settings : nullptr, out.settings, &read, error)) { error = path + ": " + error; return false; }
    for (std::size_t i = 0; i < folder_files.size() && i < read.size(); ++i) {
        folder_files[i].absent = !read[i].present;
        folder_files[i].hash = read[i].hash;
        stamps.push_back(std::move(folder_files[i]));
    }
    core::json::Object written;
    assets::write_model_import_settings(out.settings, written);
    out.settings_text = core::json::write(core::json::Value(std::move(written)));
    all.update(std::string_view(out.settings_text));
    out.digest = all.finish();
    return true;
}

const assets::Model* ProjectAssets::model(const std::string& path, const ModelInputs& in, std::string& error) JAGE_LIFETIMEBOUND {
    // the model kept is the one of these bytes: a changed source or buffer loads it again
    Seen& seen = seen_[path];
    if (seen.model != nullptr && seen.model_of == in.digest) return seen.model.get();
    if (in.rig != nullptr) {
        seen.model = in.rig;
        seen.model_of = in.digest;
        return seen.model.get();
    }
    const std::shared_ptr<ModelFiles::File> kept = files_->of(path);
    const std::unique_lock reading = lock_to_read(*kept, path);
    if (kept->model == nullptr || kept->model_of != in.digest) {
        if (std::string full; fresh_.bytes.empty() || fresh_.hash != in.source) {
            if (!file(path, full, error)) return nullptr;
            if (!read_source(full, fresh_.bytes)) { fresh_ = {}; error = "cannot read " + path; return nullptr; }
            fresh_.hash = core::sha256(fresh_.bytes);
            if (fresh_.hash != in.source) {
                fresh_ = {};
                kept->inputs = nullptr;  // the next take looks at the file as it is now
                seen.ask = 0;
                error = path + " changed while it was read";
                return nullptr;
            }
        }
        auto loaded = std::make_shared<assets::Model>();
        g_sources_parsed.fetch_add(1, std::memory_order_relaxed);
        const bool ok = assets::load_model_source(fresh_.bytes, platform::join(assets_dir(), path), *loaded, error);
        fresh_ = {};
        if (!ok) return nullptr;
        assets::apply_model_import_settings(*loaded, in.settings);
        kept->model = std::move(loaded);
        kept->model_of = in.digest;
    }
    seen.model = kept->model;
    seen.model_of = in.digest;
    return seen.model.get();
}

const assets::Model* ProjectAssets::model(const std::string& path, std::string& error) JAGE_LIFETIMEBOUND {
    const Ask ask(this);
    const std::shared_ptr<const ModelInputs> in = model_inputs(path, error);
    return in != nullptr ? model(path, *in, error) : nullptr;
}

std::string ProjectAssets::describe(std::uint64_t id) const {
    std::string name;
    const assets::ManifestEntry* e = opened_ ? entry(id, "", name) : nullptr;
    if (e == nullptr) return "asset " + assets::AssetId{id}.str() + " (not in the manifest)";
    return name.empty() ? e->path : e->path + " " + name;
}

const std::string* ProjectAssets::path_of(std::uint64_t id) const {
    std::string name;
    const assets::ManifestEntry* e = opened_ ? entry(id, "", name) : nullptr;
    return e != nullptr ? &e->path : nullptr;
}

bool ProjectAssets::clip(std::uint64_t id, Clip& out, std::string& error, std::string* derived_file) {
    std::string name;
    const assets::ManifestEntry* e = opened_ ? entry(id, "clip:", name) : nullptr;
    if (e == nullptr) { error = "clip " + assets::AssetId{id}.str() + " is in no manifest entry"; return false; }
    if (name.empty()) return document_clip(e->path, out, error, derived_file);
    const Ask ask(this);
    const std::shared_ptr<const ModelInputs> in = model_inputs(e->path, error);
    return in != nullptr && derived_clip(e->path, name, *in, {}, out, error, derived_file);
}

bool ProjectAssets::document_clip(const std::string& path, Clip& out, std::string& error, std::string* derived_file) {
    std::string full;
    std::vector<std::uint8_t> document;
    if (!file(path, full, error)) return false;
    if (!platform::read_file(full, document)) { error = "cannot read " + path; return false; }
    ModelInputs in;
    in.source = core::sha256(document);
    return derived_clip(path, {}, in, document, out, error, derived_file);
}

namespace {
// a take as its import makes it: packed on the model's rig, its contacts found or solved where the settings ask for it
bool take_of(const assets::Model& m, std::size_t index, const assets::ModelImportSettings& settings, Clip& out, std::string& error) {
    ClipSource src;
    if (!clip_from_model(m, index, src, error)) return false;
    Skeleton skeleton;
    std::vector<int> joints;
    std::string ignored;
    const bool rig = skeleton_from_model(m, m.skins.empty() ? -1 : 0, skeleton, joints, ignored);
    if (rig) import_contacts(assets::contacts_of_take(settings, src.name), skeleton, settings.rig == "none" ? std::string() : settings.rig, src);
    out = compress(src, Compression{}, rig ? &skeleton : nullptr);
    return true;
}
}  // namespace

bool ProjectAssets::clips(const std::string& path, std::vector<Clip>& out, Skeleton* rig, std::string& error) {
    const Ask ask(this);
    const std::shared_ptr<const ModelInputs> in = model_inputs(path, error);
    const assets::Model* m = in != nullptr ? model(path, *in, error) : nullptr;
    if (m == nullptr) return false;
    const auto asks = [&](const std::string& take) { return assets::contacts_of_take(in->settings, take) != assets::ModelContacts::Off; };
    if (in->rig == nullptr && std::ranges::none_of(m->clips, [&](const assets::ClipData& c) { return asks(c.name); })) return clips_of_model(*m, out, rig, error);
    const assets::ManifestEntry* e = opened_ ? manifest_.find_path(path) : nullptr;
    for (std::size_t i = 0; i < m->clips.size(); ++i) {
        // a take whose contacts take work comes from the derivation play samples, where the manifest knows it
        const std::string& name = m->clips[i].name;
        const bool known = in->rig != nullptr || (e != nullptr && asks(name) && std::ranges::any_of(e->subassets, [&](const assets::SubAsset& s) { return s.name == "clip:" + name; }) && std::ranges::none_of(m->clips.begin(), m->clips.begin() + static_cast<std::ptrdiff_t>(i), [&](const assets::ClipData& c) { return c.name == name; }));
        Clip clip;
        if (known ? !derived_clip(path, name, *in, {}, clip, error, nullptr) : !take_of(*m, i, in->settings, clip, error)) return false;
        out.push_back(std::move(clip));
    }
    std::vector<int> joints;
    std::string ignored;
    if (Skeleton own; rig != nullptr && skeleton_from_model(*m, m->skins.empty() ? -1 : 0, own, joints, ignored)) *rig = std::move(own);
    error.clear();
    return true;
}

bool ProjectAssets::take(const std::string& path, const std::string& name, Clip& out, std::string& error) {
    if (name.empty() && path.ends_with(".json")) return document_clip(path, out, error, nullptr);
    const Ask ask(this);
    const std::shared_ptr<const ModelInputs> in = model_inputs(path, error);
    if (in == nullptr) return false;
    if (!name.empty()) return derived_clip(path, name, *in, {}, out, error, nullptr);
    const assets::Model* m = model(path, *in, error);
    if (m == nullptr) return false;
    if (m->clips.empty()) { error = path + " has no clip"; return false; }
    return derived_clip(path, m->clips.front().name, *in, {}, out, error, nullptr);
}

// a model's take, or with no name a .clip.json, through the derivation cache
bool ProjectAssets::derived_clip(const std::string& path, const std::string& name, const ModelInputs& in, std::span<const std::uint8_t> document, Clip& out, std::string& error, std::string* derived_file) {
    assets::DerivationKey key;
    key.input("source", in.source);
    key.input("clip", name);
    key.input("encoder", "jage-clip");
    key.input("version", static_cast<std::uint64_t>(kClipEncoderVersion));
    key.input("settings", in.settings_text);
    // a take is what the model loader makes of the source: a loader change bumps the importer version and derives it again
    if (!name.empty()) key.input("importer", static_cast<std::uint64_t>(assets::kModelImporterVersion));
    // a model's clip reads the files beside it too (a glTF's buffers, as its loader picks them): each enters the key by its bytes
    for (const auto& [f, hash] : in.beside) {
        key.input("beside", f);
        key.input("bytes", hash);
    }
    std::vector<std::uint8_t> bytes;
    const core::Sha256 derivation = key.finish();
    if (derived_file != nullptr) *derived_file = cache_.path_of(derivation);
    const bool ok = cache_.derive(derivation, [&](std::vector<std::uint8_t>& produced) {
        g_clip_compressions.fetch_add(1, std::memory_order_relaxed);
        if (!name.empty()) {
            if (in.rig != nullptr) { error = "the package holds no take " + name + " of " + path; return false; }
            const assets::Model* m = model(path, in, error);
            if (m == nullptr) return false;
            const auto it = std::ranges::find(m->clips, name, &assets::ClipData::name);
            if (it == m->clips.end()) { error = path + " has no clip " + name + " (the manifest names it; rescan the assets)"; return false; }
            Clip take;
            if (!take_of(*m, static_cast<std::size_t>(it - m->clips.begin()), in.settings, take, error)) return false;
            produced = serialize_clip(take);
            return true;
        }
        core::json::Value v;
        core::json::ParseError pe;
        const std::string text(document.begin(), document.end());
        ClipSource src;
        if (!core::json::parse(text, v, pe)) { error = path + ": " + pe.message; return false; }
        if (!clip_from_json(v, src, error)) return false;
        produced = serialize_clip(compress(src));
        return true;
    }, bytes);
    if (!ok) { if (error.empty()) error = "clip derivation failed"; return false; }
    if (!deserialize_clip(bytes, out)) { error = "clip derivation unreadable"; return false; }
    return true;
}

bool ProjectAssets::pose_database(std::uint64_t id, PoseDatabase& out, std::string& error, std::string* derived_file) {
    std::string sub;
    const assets::ManifestEntry* e = opened_ ? entry(id, "", sub) : nullptr;
    if (e == nullptr) { error = "pose database " + assets::AssetId{id}.str() + " is in no manifest entry"; return false; }
    std::string file_path;
    std::vector<std::uint8_t> source;
    if (!file(e->path, file_path, error) || !platform::read_file(file_path, source)) {
        if (error.empty()) error = "cannot read " + e->path;
        return false;
    }
    core::json::Value doc_json;
    core::json::ParseError pe;
    const std::string text(source.begin(), source.end());
    if (!core::json::parse(text, doc_json, pe)) { error = e->path + ": " + pe.message; return false; }
    PoseDbDocument doc;
    if (!pose_database_from_json(doc_json, doc, error)) { error = e->path + ": " + error; return false; }

    const Ask ask(this);  // the whole table is of one state of its model files
    assets::DerivationKey key;
    key.input("source", core::sha256(source));
    key.input("encoder", "jage-pose-db");
    key.input("version", static_cast<std::uint64_t>(kPoseDbEncoderVersion));

    Avatar av;
    bool has_av = false;
    Skeleton sk;
    const std::uint64_t av_id = doc.avatar.empty() ? 0 : std::strtoull(doc.avatar.c_str(), nullptr, 16);
    if (av_id != 0) {
        core::json::Value av_json;
        if (!json(av_id, av_json, error) || !avatar_from_json(av_json, av, error)) return false;
        has_av = true;
        sk = av.skeleton;
        key.input("avatar", core::sha256(core::json::write(av_json)));
    }

    std::vector<Clip> loaded_clips(doc.clips.size());
    std::vector<const Clip*> clip_ptrs(doc.clips.size(), nullptr);
    for (std::size_t i = 0; i < doc.clips.size(); ++i) {
        const std::uint64_t cid = std::strtoull(doc.clips[i].clip.c_str(), nullptr, 16);
        std::string clip_derived;
        if (!clip(cid, loaded_clips[i], error, &clip_derived)) return false;
        loaded_clips[i].settings.loop = doc.clips[i].loop;
        clip_ptrs[i] = &loaded_clips[i];
        std::vector<std::uint8_t> cbytes;
        if (platform::read_file(clip_derived, cbytes)) key.input("clip", core::sha256(cbytes));
        else key.input("clip_id", cid);
        if (sk.size() == 0) {
            std::string ignored;
            (void)clip_rig(cid, sk, ignored);
        }
    }
    if (sk.size() == 0) { error = e->path + ": pose database needs an avatar or rigged clip"; return false; }

    std::vector<std::uint8_t> bytes;
    const core::Sha256 derivation = key.finish();
    if (derived_file != nullptr) *derived_file = cache_.path_of(derivation);
    const bool ok = cache_.derive(derivation, [&](std::vector<std::uint8_t>& produced) {
        PoseDatabase built;
        std::vector<std::string> warnings;
        if (!build_pose_database(doc, sk, has_av ? &av : nullptr, clip_ptrs, built, warnings, error)) return false;
        produced = serialize_pose_database(built);
        return true;
    }, bytes);
    if (!ok) { if (error.empty()) error = "pose database derivation failed"; return false; }
    if (!deserialize_pose_database(bytes, out, error)) return false;
    out.name = doc.name;
    out.tags = doc.tags;
    out.skeleton = std::move(sk);
    if (has_av) { out.avatar = std::move(av); out.has_avatar = true; }
    out.clips = std::move(loaded_clips);
    return true;
}

bool ProjectAssets::clip_rig(std::uint64_t clip, Skeleton& out, std::string& error) {
    std::string name;
    const assets::ManifestEntry* e = opened_ ? entry(clip, "clip:", name) : nullptr;
    if (e == nullptr || name.empty()) { error = "the clip is no take of a model"; return false; }
    const assets::Model* m = model(e->path, error);
    if (m == nullptr) return false;
    std::vector<int> joints;
    return skeleton_from_model(*m, m->skins.empty() ? -1 : 0, out, joints, error);
}

bool ProjectAssets::skin(std::uint64_t mesh, std::vector<std::string>& joints, std::string& error) {
    std::string name;
    const assets::ManifestEntry* e = opened_ ? entry(mesh, "mesh:", name) : nullptr;
    if (e == nullptr) { error = "mesh asset missing"; return false; }
    const assets::Model* m = model(e->path, error);
    if (m == nullptr) return false;
    // the first mesh with primitives (of that name), the node that draws it with a skin: its joints by name in joint order
    int index = -1;
    for (std::size_t i = 0; i < m->meshes.size() && index < 0; ++i) if (!m->meshes[i].primitives.empty() && (name.empty() || m->meshes[i].name == name)) index = static_cast<int>(i);
    for (const assets::NodeData& n : m->nodes) {
        if (n.mesh != index || n.skin < 0 || static_cast<std::size_t>(n.skin) >= m->skins.size()) continue;
        joints.clear();
        for (const int j : m->skins[static_cast<std::size_t>(n.skin)].joints) joints.push_back(j >= 0 && static_cast<std::size_t>(j) < m->nodes.size() ? m->nodes[static_cast<std::size_t>(j)].name : std::string());
        return true;
    }
    error = "the mesh has no skin";
    return false;
}

}  // namespace jage::animation::detail

namespace jage::animation {

std::uint64_t clip_compressions() noexcept { return detail::g_clip_compressions.load(std::memory_order_relaxed); }
std::uint64_t model_sources_read() noexcept { return detail::g_sources_read.load(std::memory_order_relaxed); }
std::uint64_t model_sources_parsed() noexcept { return detail::g_sources_parsed.load(std::memory_order_relaxed); }

bool project_model_of(std::string_view project, std::string_view asset_path, assets::Model& out, std::string& error) {
    detail::ProjectAssets pa{std::string(project)};
    const assets::Model* m = pa.model(std::string(asset_path), error);
    if (m == nullptr) return false;
    out = *m;
    return true;
}

bool project_clips_of(std::string_view project, std::string_view asset_path, std::vector<Clip>& out, Skeleton* rig, std::string& error) {
    if (asset_path.ends_with(".json")) return clips_of(platform::join(platform::join(project, "assets"), asset_path), out, rig, error);
    detail::ProjectAssets pa{std::string(project)};
    return pa.clips(std::string(asset_path), out, rig, error);
}

void project_takes_of(std::string_view project, std::span<const ProjectTake> takes, const std::function<bool(std::size_t index, Clip& clip, const std::string& failure)>& ended) {
    detail::ProjectAssets pa{std::string(project)};
    for (std::size_t i = 0; i < takes.size(); ++i) {
        Clip clip;
        std::string failure;
        if (!pa.take(takes[i].path, takes[i].take, clip, failure) && failure.empty()) failure = "the take did not derive";
        if (!ended(i, clip, failure)) return;
    }
}

std::string model_rig_path(std::uint64_t model) { return "cache/motion/" + assets::AssetId{model}.str() + ".rig"; }

bool derive_model_clips(std::string_view project_folder, std::string_view model_path, std::vector<std::string>& files, std::string& error, std::string* rig) {
    detail::ProjectAssets project{std::string(project_folder)};
    assets::Manifest manifest;
    if (std::string file; !project.opened() || !assets::manifest_file(project.root(), file, error) || !manifest.load(file)) { error = "the asset manifest did not open" + (error.empty() ? std::string() : ": " + error); return false; }
    const assets::ManifestEntry* e = manifest.find_path(model_path);
    if (e == nullptr) { error = std::string(model_path) + " is not in the manifest"; return false; }
    const detail::ProjectAssets::Ask ask(&project);
    for (const assets::SubAsset& s : e->subassets) {
        if (!s.name.starts_with("clip:")) continue;
        Clip clip;
        std::string file;
        if (!project.clip(s.id.value, clip, error, &file)) { error = s.name + " of " + std::string(model_path) + ": " + error; return false; }
        files.push_back(std::move(file));
    }
    return rig == nullptr || project.rig(std::string(model_path), *rig, error);
}

bool derive_motion(std::string_view project_folder, std::span<const MotionId> ids, const std::function<bool(std::size_t index, bool derived, const std::string& failure)>& ended, std::string& error) {
    detail::ProjectAssets project{std::string(project_folder)};
    if (!project.opened()) { error = "the asset manifest did not open"; return false; }
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const std::uint64_t before = project.derivation_misses();
        std::string failure;
        bool ok = false;
        if (ids[i].pose_database) {
            PoseDatabase db;
            ok = project.pose_database(ids[i].id, db, failure);
        } else {
            Clip clip;
            ok = project.clip(ids[i].id, clip, failure);
        }
        if (!ok && failure.empty()) failure = "the derivation failed";
        if (!ended(i, project.derivation_misses() != before, ok ? std::string() : failure)) break;
    }
    return true;
}

bool derive_clip_documents(std::string_view project_folder, std::span<const std::string> clip_paths, std::vector<std::string>& files, std::string& error) {
    detail::ProjectAssets project{std::string(project_folder)};
    assets::Manifest manifest;
    if (std::string file; !project.opened() || !assets::manifest_file(project.root(), file, error) || !manifest.load(file)) { error = "the asset manifest did not open" + (error.empty() ? std::string() : ": " + error); return false; }
    const std::size_t n = clip_paths.size();
    std::vector<std::uint64_t> ids(n);
    std::vector<std::size_t> first(n);
    std::map<std::array<std::uint8_t, 32>, std::size_t> by_bytes;
    std::vector<std::size_t> unique;
    for (std::size_t i = 0; i < n; ++i) {
        const std::string& path = clip_paths[i];
        const assets::ManifestEntry* e = manifest.find_path(path);
        if (e == nullptr) { error = "assets/" + path + " is not in the manifest"; return false; }
        ids[i] = e->id.value;
        std::string full;
        std::vector<std::uint8_t> bytes;
        if (!project.file(path, full, error) || !platform::read_file(full, bytes)) { error = "assets/" + path + ": " + (error.empty() ? std::string("cannot read the file") : error); return false; }
        // documents of the same bytes share one derivation: the first derives it on a worker, the others read it after
        first[i] = by_bytes.emplace(core::sha256(bytes).bytes, i).first->second;
        if (first[i] == i) unique.push_back(i);
    }
    std::vector<std::string> out(n), errors(n);
    std::vector<std::uint8_t> failed(n, 0);
    jobs::Counter done;
    jobs::parallel_for(jobs::ParallelForDesc{"clip-documents", "animation", unique.size(), 8, [&](std::size_t begin, std::size_t end) {
        detail::ProjectAssets worker{std::string(project_folder)};
        for (std::size_t k = begin; k < end; ++k) {
            const std::size_t i = unique[k];
            Clip clip;
            failed[i] = worker.clip(ids[i], clip, errors[i], &out[i]) ? 0 : 1;
        }
    }, &done});
    jobs::wait(done);
    for (std::size_t i = 0; i < n; ++i) {
        if (first[i] != i) {
            Clip clip;
            failed[i] = project.clip(ids[i], clip, errors[i], &out[i]) ? 0 : 1;
        }
        if (failed[i] != 0) { error = "assets/" + clip_paths[i] + ": " + (errors[i].empty() ? std::string("clip derivation failed") : errors[i]); return false; }
        files.push_back(std::move(out[i]));
    }
    return true;
}

}  // namespace jage::animation
