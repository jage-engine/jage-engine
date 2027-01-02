// Writes below a held folder sent through its handle while a WritesThrough lives (manual 04, "Held folders").
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include "file_internal.hpp"

namespace jage::platform {
namespace {

struct Route {
    const HeldFolder* folder;
    std::string root;
};

struct Routes {
    std::shared_mutex mutex;
    std::vector<Route> list;
    std::atomic<std::size_t> count{0};
};

// never destroyed: a scope may end in a static destructor that runs after this one would
Routes& routes() {
    static Routes* r = new Routes();
    return *r;
}

// set while routed work runs, so a backend that writes by path inside it is not sent round again
constinit thread_local bool routing = false;

struct Routing {
    bool previous = routing;
    Routing() noexcept { routing = true; }
    ~Routing() { routing = previous; }
    Routing(const Routing&) = delete;
    Routing& operator=(const Routing&) = delete;
};

struct Found {
    const HeldFolder* folder;
    std::string relative, path;
};

std::string absolute_spelling(std::string_view path) { return absolute_path(path); }

// `work` on the held folder over `path`, under the shared lock, so the WritesThrough and its folder outlast it; a refusal is told after it.
template <class Work>
std::optional<bool> through(std::string_view path, Work&& work) {
    Routes& r = routes();
    if (routing || r.count.load(std::memory_order_acquire) == 0) return std::nullopt;
    const std::string p = absolute_spelling(path);
    std::optional<bool> done;
    std::string refusal;
    {
        const std::shared_lock lock(r.mutex);
        for (const Route& x : r.list) {
            if (!p.starts_with(x.root)) continue;
            const bool at = p.size() == x.root.size(), below = !at && (x.root.back() == '/' || p[x.root.size()] == '/');
            if (!at && !below) continue;
            const Routing in;
            const std::size_t skip = at ? p.size() : x.root.back() == '/' ? x.root.size() : x.root.size() + 1;
            done = work(Found{x.folder, p.substr(skip), p}, refusal);
            break;
        }
    }
    const detail::KeepSystemError keep;
    // a sink whose own write is refused here is not told of it again
    static constinit thread_local bool telling = false;
    if (!refusal.empty() && !telling) {
        telling = true;
        core::emit(core::Severity::Warning, "platform", refusal);
        telling = false;
    }
    return done;
}

bool refused(const Found& f, std::string_view what, const std::string& why, std::string& refusal) {
    refusal = "cannot " + std::string(what) + " " + f.path + " through the held folder " + f.folder->folder_path() + ": " + why;
    return false;
}

}  // namespace

WritesThrough::WritesThrough(const HeldFolder& folder, std::string_view spelling) : folder_(&folder) {
    Routes& r = routes();
    const std::unique_lock lock(r.mutex);
    for (const std::string& root : {absolute_spelling(folder.folder_path()), absolute_spelling(spelling)})
        if (!root.empty()) r.list.push_back(Route{folder_, root});
    r.count.store(r.list.size(), std::memory_order_release);
}

WritesThrough::~WritesThrough() {
    Routes& r = routes();
    const std::unique_lock lock(r.mutex);
    std::erase_if(r.list, [&](const Route& x) { return x.folder == folder_; });
    r.count.store(r.list.size(), std::memory_order_release);
}

namespace detail {

std::optional<bool> route_write(std::string_view path, std::span<const std::uint8_t> data) {
    return through(path, [&](const Found& f, std::string& refusal) {
        std::string why;
        return f.folder->write_below(f.relative, data, why) || refused(f, "write", why, refusal);
    });
}

std::optional<bool> route_create(std::string_view path, std::span<const std::uint8_t> data, bool* exists_out) {
    return through(path, [&](const Found& f, std::string& refusal) {
        std::string why;
        bool there = false;
        const bool made = f.folder->create_below(f.relative, data, there, why);
        if (exists_out != nullptr) *exists_out = there;
        return made || (!there && refused(f, "create", why, refusal));
    });
}

std::optional<bool> route_copy(std::string_view from, std::string_view to, bool* cloned) {
    return through(to, [&](const Found& f, std::string& refusal) {
        std::string why;
        bool there = false;
        if (f.folder->copy_below(from, f.relative, there, cloned, why)) return true;
        return !there && refused(f, "copy " + std::string(from) + " to", why, refusal);
    });
}

std::optional<bool> route_make(std::string_view path) {
    return through(path, [&](const Found& f, std::string& refusal) {
        std::string why;
        return f.folder->make_below(f.relative, why) || refused(f, "create the folder", why, refusal);
    });
}

std::optional<bool> route_executable(std::string_view path) {
    return through(path, [&](const Found& f, std::string& refusal) {
        std::string why;
        return f.folder->mark_executable_below(f.relative, why) || refused(f, "mark executable", why, refusal);
    });
}

std::optional<bool> route_remove(std::string_view path, bool folder) {
    return through(path, [&](const Found& f, std::string& refusal) {
        if (!exists(f.path) && !is_link(f.path)) return false;
        std::string why;
        return f.folder->remove_below(f.relative, why, folder) || refused(f, "remove", why, refusal);
    });
}

std::optional<bool> route_remove_tree(std::string_view path) {
    return through(path, [&](const Found& f, std::string& refusal) {
        if (!exists(f.path) && !is_link(f.path)) return false;
        std::string why;
        return f.folder->remove_tree_below(f.relative, why) || refused(f, "remove", why, refusal);
    });
}

}  // namespace detail
}  // namespace jage::platform
