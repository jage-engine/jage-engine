// Read-only mounted trees over the file functions (manual 28): a built game's packs answer below their root.
#include <algorithm>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/file_format.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/file_reads.hpp"
#include "jage/platform/mount_preview.hpp"

namespace jage::platform {
namespace {

struct Mount {
    std::string root;
    std::shared_ptr<const MountedTree> tree;
};

struct Mounts {
    std::shared_mutex mutex;
    std::vector<Mount> list;
    std::atomic<std::size_t> count{0};
};

// never destroyed: a mount's owner may unmount from a static destructor that runs after this one would
Mounts& mounts() {
    static Mounts* m = new Mounts();
    return *m;
}

struct Package {
    std::mutex mutex;
    PackageRoots roots;
};

Package& package() {
    static Package* p = new Package();
    return *p;
}

struct Watchers {
    std::mutex mutex;
    std::vector<std::shared_ptr<MountWatch::State>> list;
};

Watchers& watchers() {
    static Watchers* w = new Watchers();
    return *w;
}

bool at_or_below_root(const std::string& path, const std::string& root) {
    return path == root || (path.size() > root.size() && path.compare(0, root.size(), root) == 0 && (root.back() == '/' || path[root.size()] == '/'));
}

}  // namespace

void MountedTree::prefetch(std::span<const std::string>) const {}
bool MountedTree::read_range(std::string_view relative, std::uint64_t offset, std::size_t count,
                             std::vector<std::uint8_t>& out, std::string& error) const {
    std::vector<std::uint8_t> bytes;
    if (!read(relative, bytes) || offset > bytes.size() || count > bytes.size() - offset) {
        error = "cannot read range of " + std::string(relative);
        return false;
    }
    const auto part = std::span(bytes).subspan(static_cast<std::size_t>(offset), count);
    out.assign(part.begin(), part.end());
    return true;
}

std::size_t MountedTree::read_ahead_files(std::span<const std::string>, std::uint64_t, std::span<std::uint64_t>) const { return 0; }
bool MountedTree::map(std::string_view, std::span<const std::uint8_t>&, std::shared_ptr<const void>&) const { return false; }
void MountedTree::unload(std::span<const std::uint8_t>) const noexcept {}
void MountedTree::read_ahead(std::span<const std::uint8_t>) const noexcept {}

struct MountWatch::State {
    std::string path;
    std::mutex run;
    std::function<void()> callback;
};

MountWatch::~MountWatch() { reset(); }
MountWatch::MountWatch(MountWatch&& o) noexcept : state_(std::move(o.state_)) {}
MountWatch& MountWatch::operator=(MountWatch&& o) noexcept {
    if (this != &o) { reset(); state_ = std::move(o.state_); }
    return *this;
}

void MountWatch::reset() noexcept {
    if (state_ == nullptr) return;
    {
        Watchers& w = watchers();
        const std::lock_guard lock(w.mutex);
        std::erase(w.list, state_);
    }
    const auto state = std::move(state_);
    const std::lock_guard running(state->run);
    state->callback = nullptr;
}

MountWatch watch_mount(std::string_view path, std::function<void()> callback) {
    MountWatch out;
    out.state_ = std::make_shared<MountWatch::State>();
    out.state_->path = normalize(path);
    out.state_->callback = std::move(callback);
    Watchers& w = watchers();
    const std::lock_guard lock(w.mutex);
    w.list.push_back(out.state_);
    return out;
}

std::string MountedTree::miss_note() const { return {}; }

void MountedTree::grew() const {
    std::vector<std::string> roots;
    {
        Mounts& m = mounts();
        const std::shared_lock lock(m.mutex);
        for (const Mount& x : m.list) if (x.tree.get() == this) roots.push_back(x.root);
    }
    std::vector<std::shared_ptr<MountWatch::State>> due;
    {
        Watchers& w = watchers();
        const std::lock_guard lock(w.mutex);
        for (const auto& state : w.list)
            if (std::ranges::any_of(roots, [&](const std::string& r) { return at_or_below_root(state->path, r); })) due.push_back(state);
    }
    for (const auto& state : due) {
        const std::lock_guard running(state->run);
        if (state->callback) state->callback();
    }
    // after the watchers: a reader that keys on the revision sees the new one only with refreshed databases
    revision_.fetch_add(1, std::memory_order_acq_rel);
}

void mount(std::string_view root, std::shared_ptr<const MountedTree> tree) {
    Mounts& m = mounts();
    const std::unique_lock lock(m.mutex);
    const std::string r = normalize(root);
    std::erase_if(m.list, [&](const Mount& x) { return x.root == r; });
    m.list.push_back(Mount{r, std::move(tree)});
    m.count.store(m.list.size(), std::memory_order_release);
}

void unmount(std::string_view root) {
    Mounts& m = mounts();
    const std::unique_lock lock(m.mutex);
    const std::string r = normalize(root);
    std::erase_if(m.list, [&](const Mount& x) { return x.root == r; });
    m.count.store(m.list.size(), std::memory_order_release);
}

std::size_t read_ahead_files(std::span<const std::string> paths, std::uint64_t limit, std::span<std::uint64_t> asked) {
    if (paths.empty() || asked.size() < paths.size()) return 0;
    std::shared_ptr<const MountedTree> tree;
    std::vector<std::string> relative;
    relative.reserve(paths.size());
    for (const std::string& path : paths) {
        detail::MountHit at = detail::mounted(path);
        if (tree == nullptr) tree = at.tree;
        relative.push_back(at.tree != nullptr && at.tree == tree ? std::move(at.relative) : std::string());
    }
    return tree != nullptr ? tree->read_ahead_files(relative, limit, asked) : 0;
}

namespace detail {

namespace {

constinit thread_local const MountHit* preview = nullptr;
constinit thread_local FileReads reads_here;
constinit thread_local const std::string* beneath_root = nullptr;

bool at_or_below(const std::string& path, const std::string& root) {
    return path == root || (path.size() > root.size() && path.compare(0, root.size(), root) == 0 && (root.back() == '/' || path[root.size()] == '/'));
}

MountHit deepest(std::string_view path, const std::string* skipped) {
    Mounts& m = mounts();
    if (preview == nullptr && m.count.load(std::memory_order_acquire) == 0) return {};
    const std::string p = normalize(path);
    const std::shared_lock lock(m.mutex);
    const auto matches = [&](const std::string& root) {
        return !root.empty() && (beneath_root == nullptr || !at_or_below(root, *beneath_root)) &&
               (skipped == nullptr || !at_or_below(root, *skipped)) && at_or_below(p, root);
    };
    const Mount* best = nullptr;
    for (const Mount& x : m.list)
        if (matches(x.root) && (best == nullptr || x.root.size() > best->root.size())) best = &x;
    const bool staged = preview != nullptr && (best == nullptr || preview->root.size() >= best->root.size()) && matches(preview->root);
    if (!staged && best == nullptr) return {};
    const auto& root = staged ? preview->root : best->root;
    const std::size_t skip = root.back() == '/' ? root.size() : root.size() + 1;
    return MountHit{staged ? preview->tree : best->tree, p.size() == root.size() ? std::string() : p.substr(skip), root};
}

}  // namespace

MountPreview::MountPreview(std::string_view root, std::shared_ptr<const MountedTree> tree)
    : hit_{std::move(tree), {}, normalize(root)}, previous_(preview) { preview = &hit_; }
MountPreview::~MountPreview() { preview = previous_; }

BeneathMountScope::BeneathMountScope(std::string_view root) : root_(normalize(root)), previous_(beneath_root) { beneath_root = &root_; }
BeneathMountScope::~BeneathMountScope() { beneath_root = previous_; }

MountHit mounted(std::string_view path) { return deepest(path, nullptr); }

MountHit mounted_beneath(std::string_view path, std::string_view root) {
    const std::string r = normalize(root);
    return deepest(path, &r);
}

void count_file_read(std::uint64_t bytes) noexcept {
    ++reads_here.files;
    reads_here.bytes += bytes;
}

bool mount_read(const MountHit& m, std::vector<std::uint8_t>& out) {
    const bool ok = m.tree->read(m.relative, out);
    count_file_read(out.size());
    return ok;
}

bool mount_stat(const MountHit& m, FileInfo& out) {
    if (!m.tree->stat(m.relative, out)) return false;
    out.name = std::string(file_name(m.relative));
    return true;
}

bool mount_is_directory(const MountHit& m) {
    FileInfo info;
    return m.tree->stat(m.relative, info) && info.directory;
}

bool mount_map(const MountHit& m, const std::uint8_t*& data, std::size_t& size, std::shared_ptr<const void>& keep, std::shared_ptr<const MountedTree>& tree) {
    std::span<const std::uint8_t> bytes;
    std::shared_ptr<const void> owner;
    tree = m.tree;
    if (!m.tree->map(m.relative, bytes, owner) || owner == nullptr) {
        tree.reset();
        auto copy = std::make_shared<std::vector<std::uint8_t>>();
        if (!m.tree->read(m.relative, *copy)) return false;
        bytes = std::span<const std::uint8_t>(copy->data(), copy->size());
        owner = std::move(copy);
    }
    data = bytes.empty() ? reinterpret_cast<const std::uint8_t*>("") : bytes.data();
    size = bytes.size();
    keep = std::move(owner);
    return true;
}

bool refuse_write(const MountHit& m, std::string_view path, std::string_view what) {
    core::emit(core::Severity::Warning, "platform", std::string("cannot ") + std::string(what) + " " + std::string(path) + ": it lies below " + m.root + ", a read-only mount");
    return false;
}

bool newer_engine_wrote(std::string_view path, std::string* why) {
    std::string text;
    if (!newer_engine_file(path, text)) return false;
    if (why != nullptr) *why = std::move(text);
    else core::emit(core::Severity::Error, "platform", std::string(path) + " is not written, it stays as it is: " + text);
    return true;
}

}  // namespace detail

FileReads thread_file_reads() noexcept { return detail::reads_here; }

bool newer_engine_file(std::string_view path, std::string& why) {
    const std::string_view name = file_name(path);
    if (!name.ends_with(".json") && std::none_of(std::begin(core::kFileFormats), std::end(core::kFileFormats), [&](const core::FileFormat& f) { return !f.file.empty() && f.file == name; })) return false;
    std::string head;
    bool cut = false;
    if (!detail::read_head(path, core::kFormatHead, head)) return false;
    if (core::newer_file(name, head, why, &cut)) return true;
    // a nested member stands before the version: the whole file answers
    return cut && head.size() == core::kFormatHead && read_text(path, head) && core::newer_file(name, head, why);
}

std::uint64_t mount_revision(std::string_view path) {
    const detail::MountHit m = detail::mounted(path);
    return m ? m.tree->revision() : 0;
}

std::string mount_miss_note(std::string_view path) {
    const detail::MountHit m = detail::mounted(path);
    return m ? m.tree->miss_note() : std::string();
}

std::vector<std::string> sealed_parts(std::string_view root) {
    std::vector<std::string> out;
    if (root.empty() || read_only_root(root).empty()) return out;
    std::vector<FileInfo> entries;
    if (!list_directory(join(root, "sealed"), entries)) return out;
    for (const FileInfo& e : entries)
        if (e.directory && !e.name.empty() && e.name.front() != '.' && e.name.find_first_of("/\\:") == std::string::npos) out.push_back(e.name);
    std::ranges::sort(out);
    return out;
}

std::string read_only_root(std::string_view path) {
    const detail::MountHit m = detail::mounted(path);
    return m ? m.root : std::string();
}

PackageRoots package_roots() {
    Package& p = package();
    const std::lock_guard lock(p.mutex);
    return p.roots;
}

void set_package_roots(PackageRoots roots) {
    Package& p = package();
    const std::lock_guard lock(p.mutex);
    p.roots = std::move(roots);
}
}  // namespace jage::platform
