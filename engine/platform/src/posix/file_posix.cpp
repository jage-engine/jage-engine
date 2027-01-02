#include "jage/core/profile_stream.hpp"
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#if defined(__linux__)
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/vfs.h>
#endif
#if defined(__APPLE__)
#include <sys/clonefile.h>
#include <sys/mount.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <set>
#if defined(__EMSCRIPTEN__)
#include <utility>
#include <vector>
#endif

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#include <sys/acl.h>
#include <sys/param.h>
#endif

#include <optional>
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/file_reads.hpp"
#include "jage/platform/secret.hpp"
#include "../common/file_internal.hpp"
#include "../common/role_folder_internal.hpp"
#include "interrupted.hpp"
#include "open_file.hpp"
#include "jage/platform/web.hpp"
#if defined(__ANDROID__)
#include "../android/android_internal.hpp"
#endif

namespace jage::platform {
namespace {
bool write_all(int fd, const std::uint8_t* data, std::size_t size);
bool make_folder_at(int parent, const char* name, ::mode_t mode);
bool give_owner_rights(int parent, const char* name, bool (*wanted)(const struct ::stat&));
// a folder of this user that lacks rights of its owner
bool lacks_owner_rights(const struct ::stat& st) { return S_ISDIR(st.st_mode) && (st.st_mode & 0700) != 0700 && st.st_uid == ::geteuid(); }
// one its owner may read and write and not enter, as a narrowed mask leaves it; every other lock is the user's choice
bool born_closed(const struct ::stat& st) { return lacks_owner_rights(st) && (st.st_mode & 0700) == 0600; }
}  // namespace
#if defined(__APPLE__)
// A clone takes these along ("Locked" in the Finder); with them nobody could write or remove the copy.
namespace { constexpr std::uint32_t kLockFlags = UF_IMMUTABLE | UF_APPEND; }
#endif

namespace {
std::atomic<bool (*)(const char*)> interrupt_fault{nullptr};
// True when a test ends this attempt of `call` as a signal does.
bool interrupted(const char* call) noexcept {
    bool (*fault)(const char*) = interrupt_fault.load(std::memory_order_acquire);
    if (fault == nullptr || !fault(call)) return false;
    errno = EINTR;
    return true;
}
}  // namespace
void detail::set_interrupt_fault(bool (*fault)(const char* call)) noexcept { interrupt_fault.store(fault, std::memory_order_release); }

DIR* detail::open_directory(const char* path) noexcept {
    DIR* d = nullptr;
    do d = interrupted("opendir") ? nullptr : ::opendir(path); while (d == nullptr && errno == EINTR);
    return d;
}
DIR* detail::open_directory(int folder) noexcept {
    DIR* d = nullptr;
    do d = interrupted("fdopendir") ? nullptr : ::fdopendir(folder); while (d == nullptr && errno == EINTR);
    return d;
}
const dirent* detail::next_entry(DIR* stream) noexcept {
    for (;;) {
        if (!interrupted("readdir")) {
            errno = 0;
            if (const dirent* e = ::readdir(stream)) return e;
        }
        if (errno != EINTR) return nullptr;
    }
}
bool detail::flush_file(int fd) noexcept {
    int rc = -1;
    do rc = interrupted("fsync") ? -1 : ::fsync(fd); while (rc != 0 && errno == EINTR);
    return rc == 0;
}
bool detail::close_written(int fd, bool ok, bool flushed) noexcept {
    const int err = errno;
    const bool closed = ::close(fd) == 0 && !interrupted("close");
    if (!ok) { errno = err; return false; }
    return closed || (flushed && errno == EINTR);
}
detail::KeepSystemError::KeepSystemError() noexcept : error_(static_cast<unsigned long>(errno)) {}
detail::KeepSystemError::~KeepSystemError() { errno = static_cast<int>(error_); }

namespace {
// A pipe has no file size. Read the descriptor that met the writer through to EOF.
bool read_stream_and_close(int fd, std::uint64_t max_bytes, std::vector<std::uint8_t>& out) {
    out.clear();
    std::uint8_t part[65536];
    for (;;) {
        const ssize_t n = ::read(fd, part, sizeof part);
        if (n < 0 && errno == EINTR) continue;
        if (n == 0) { ::close(fd); return true; }
        if (n < 0 || static_cast<std::uint64_t>(n) > max_bytes - out.size()) {
            const int err = n < 0 ? errno : EFBIG;
            ::close(fd);
            out.clear();
            errno = err;
            return false;
        }
        out.insert(out.end(), part, part + n);
    }
}

bool read_system_file(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    JAGE_PROFILE_ZONE("file.read", "platform");
    const std::string p(path);
    const int fd = detail::open_file(p.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct ::stat st{};
    // the failing call's error, past the close
    const auto fail = [fd](int err) { ::close(fd); errno = err; return false; };
    if (::fstat(fd, &st) != 0) return fail(errno);
    if (S_ISDIR(st.st_mode)) return fail(EISDIR);
    if (S_ISFIFO(st.st_mode)) return read_stream_and_close(fd, max_bytes, out);
    if (static_cast<std::uint64_t>(st.st_size) > max_bytes) return fail(EFBIG);
    out.resize(static_cast<std::size_t>(st.st_size));
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t n = ::read(fd, out.data() + done, out.size() - done);
        if (n < 0) { if (errno == EINTR) continue; return fail(errno); }
        if (n == 0) break;
        done += static_cast<std::size_t>(n);
    }
    ::close(fd);
    out.resize(done);
    if (!out.empty()) core::profile_point(core::TraceKind::Counter, "file-read-bytes", "platform", static_cast<std::int64_t>(out.size()));
    detail::count_file_read(out.size());
    return true;
}
}  // namespace

namespace {
std::string system_words(int err) { return std::string(std::strerror(err)) + " (errno " + std::to_string(err) + ")"; }
}  // namespace

std::string read_failure(std::string_view path) {
    const int err = errno;
    if (refused_by_confinement()) return "it lies outside the folders this MCP server may use";
    if (detail::mounted(path)) return "the mounted package does not hold it, or its entry does not read";
    return system_words(err);
}

std::string write_failure(std::string_view path) {
    const int err = errno;
    if (refused_by_confinement()) return "it lies outside the folders this MCP server may use";
    if (const detail::MountHit m = detail::mounted(path)) return "it lies below " + m.root + ", a read-only mount";
    if (std::string why; newer_engine_file(path, why)) return why;
    return system_words(err);
}

bool read_file_bounded(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (const detail::MountHit m = detail::mounted(path)) {
        FileInfo info;
        if (!detail::mount_stat(m, info) || info.size > max_bytes) return false;
        return detail::mount_read(m, out) && out.size() <= max_bytes;
    }
    return read_system_file(path, max_bytes, out);
}

bool read_disk_file(std::string_view path, std::vector<std::uint8_t>& out) { return read_system_file(path, ~std::uint64_t{0}, out); }

std::optional<bool> detail::read_stream(std::string_view path, std::vector<std::uint8_t>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (detail::mounted(path)) return {};
    const int fd = detail::open_file(std::string(path).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    struct ::stat st{};
    if (::fstat(fd, &st) != 0 || S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) { ::close(fd); return {}; }
    return read_stream_and_close(fd, ~std::uint64_t{0}, out);
}

bool read_file(std::string_view path, std::vector<std::uint8_t>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    return read_file_bounded(path, ~std::uint64_t{0}, out);
}

bool read_text(std::string_view path, std::string& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    std::vector<std::uint8_t> bytes;
    if (!read_file(path, bytes)) return false;
    out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return true;
}

bool read_file_below(std::string_view root, std::string_view relative, std::uint64_t max_bytes, std::vector<std::uint8_t>& out, BelowRead mode) {
    if (detail::refused_path(join(root, relative), detail::FileUse::Read)) return false;
    out.clear();
    if (detail::mounted(join(root, relative))) return false;
    JAGE_PROFILE_ZONE("file.read", "platform");
    int dir = detail::open_file(std::string(root).c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    std::size_t i = 0;
    while (dir >= 0) {
        const std::size_t j = std::min(relative.find('/', i), relative.size());
        const std::string part(relative.substr(i, j - i));
        if (part.empty() || part == "." || part == "..") break;
        // O_NONBLOCK: a FIFO at the name cannot hold the open
        const int next = detail::open_file_at(dir, part.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | (j == relative.size() ? O_NONBLOCK : O_DIRECTORY));
        ::close(dir);
        dir = -1;
        if (next < 0) return false;
        if (j < relative.size()) { dir = next; i = j + 1; continue; }
        // no second name; none at all when a writer renamed a new file over it after the open
        struct ::stat st{};
        const bool head = mode == BelowRead::Head;
        bool ok = ::fstat(next, &st) == 0 && S_ISREG(st.st_mode) && (head || (st.st_nlink <= 1 && static_cast<std::uint64_t>(st.st_size) <= max_bytes));
        if (ok) out.resize(static_cast<std::size_t>(std::min(static_cast<std::uint64_t>(st.st_size), head ? max_bytes : ~std::uint64_t{0})));
        std::size_t done = 0;
        while (ok && done < out.size()) {
            const ssize_t n = ::read(next, out.data() + done, out.size() - done);
            if (n < 0) { ok = errno == EINTR; continue; }
            if (n == 0) break;
            done += static_cast<std::size_t>(n);
        }
        ::close(next);
        out.resize(ok ? done : 0);
        if (!out.empty()) core::profile_point(core::TraceKind::Counter, "file-read-bytes", "platform", static_cast<std::int64_t>(out.size()));
        detail::count_file_read(out.size());
        return ok;
    }
    if (dir >= 0) ::close(dir);
    return false;
}

namespace {
// A new file beside `path`, its name in `tmp`; mkstemp opens it, so a signal may end that too.
int open_temp_beside(const std::string& path, std::string& tmp) {
    int fd = -1;
    do {
        tmp = path + ".tmp-XXXXXX";
        fd = interrupted("mkstemp") ? -1 : ::mkstemp(tmp.data());
    } while (fd < 0 && errno == EINTR);
    return fd;
}
// False with the failing call's errno.
bool write_whole(std::string_view path, std::span<const std::uint8_t> data) {
    const std::string p(path);
    std::string tmp;
    const int fd = open_temp_beside(p, tmp);
    if (fd < 0) return false;
    bool ok = write_all(fd, data.data(), data.size());
    if (ok) detail::flush_pause(path);
    ok = detail::close_written(fd, ok && detail::flush_file(fd));
    if (ok) {
        ::chmod(tmp.c_str(), 0644);
        ok = ::rename(tmp.c_str(), p.c_str()) == 0;
    }
    if (ok) return true;
    const detail::KeepSystemError keep;
    ::unlink(tmp.c_str());
    return false;
}
}  // namespace

bool write_file(std::string_view path, std::span<const std::uint8_t> data) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "write");
    if (detail::newer_engine_wrote(path)) return false;
    if (const std::optional<bool> r = detail::route_write(path, data)) return *r;
    detail::write_pause(path);
    JAGE_PROFILE_ZONE("file.write", "platform");
    return write_whole(path, data) || detail::refuse_full_disk(path, data.size());
}

namespace {
// Where an open folder lies now, as the system names it; empty when it cannot say.
std::string folder_path_of(int fd) {
#if defined(__APPLE__)
    char buf[MAXPATHLEN];
    if (::fcntl(fd, F_GETPATH, buf) == -1) return {};
    return std::string(buf);
#else
    char buf[PATH_MAX];
    const std::string link = "/proc/self/fd/" + std::to_string(fd);
    const ssize_t n = ::readlink(link.c_str(), buf, sizeof(buf));
    if (n <= 0 || static_cast<std::size_t>(n) >= sizeof(buf)) return {};
    return std::string(buf, static_cast<std::size_t>(n));
#endif
}
}  // namespace

namespace {
// The folder that holds `relative`'s last part, opened from `r` through folder handles; -1 with `error` when a part cannot be opened or leads out.
int open_parent_below(const std::string& r, std::string_view relative, bool make_folders, std::string& leaf, std::string& error) {
    const std::string name = "path " + detail::quoted(relative);
    int dir = detail::open_file(r.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) { error = name + ": its root " + detail::quoted(r) + " cannot be opened"; return -1; }
    const auto fail = [&](std::string text) { if (dir >= 0) ::close(dir); dir = -1; error = std::move(text); return -1; };
    std::size_t i = 0;
    while (true) {
        const std::size_t j = std::min(relative.find('/', i), relative.size());
        const std::string part(relative.substr(i, j - i));
        if (j == relative.size()) { leaf = part; break; }
        i = j + 1;
        const std::string at = join(r, relative.substr(0, j));
        struct ::stat st{};
        bool there = ::fstatat(dir, part.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0;
        if (!there && errno == ENOENT && make_folders && (make_folder_at(dir, part.c_str(), 0755) || errno == EEXIST)) there = ::fstatat(dir, part.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0;
        if (!there) return fail(name + ": the folder " + detail::quoted(at) + " cannot be opened");
        const bool link = S_ISLNK(st.st_mode);
        const int next = detail::open_file_at(dir, part.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | (link ? 0 : O_NOFOLLOW));
        if (next < 0) return fail(name + ": the folder " + detail::quoted(at) + (errno == ELOOP ? " turned into a link while it was opened" : " cannot be opened"));
        ::close(dir);
        dir = next;
        if (!link) continue;
        // a link is followed only to a folder that lies below the root now, by the open folder's own name
        const std::string now = folder_path_of(dir);
        if (now.empty() || !detail::root_contains(now, r)) return fail(name + " goes through the link " + detail::quoted(at) + " to " + detail::quoted(now) + ", outside its root " + detail::quoted(r));
    }
    if (leaf.empty() || leaf == "." || leaf == "..") return fail(name + " names no file");
    return dir;
}
}  // namespace

bool write_file_below(std::string_view root, std::string_view relative, std::span<const std::uint8_t> data, std::string& error, bool make_folders) {
    if (detail::refused_path(join(root, relative), detail::FileUse::Write)) { error = detail::outside_text(join(root, relative)); return false; }
    detail::write_below_pause();
    const std::string full = join(root, relative);
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "write");
    if (std::string newer; detail::newer_engine_wrote(full, &newer)) { error = full + ": " + newer; return false; }
    JAGE_PROFILE_ZONE("file.write", "platform");
    const std::string r(root);
    std::string leaf;
    int dir = open_parent_below(r, relative, make_folders, leaf, error);
    if (dir < 0) return false;
    const auto fail = [&](std::string text) { if (dir >= 0) ::close(dir); dir = -1; error = std::move(text); return false; };
    static std::atomic<std::uint64_t> counter{0};
    const std::string tmp = leaf + ".tmp-" + std::to_string(::getpid()) + "-" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
    const int fd = detail::open_file_at(dir, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    if (fd < 0) return fail("cannot write " + full + detail::full_disk(full, data.size()));
    bool ok = write_all(fd, data.data(), data.size()) && ::fchmod(fd, 0644) == 0 && detail::flush_file(fd);
    ok = detail::close_written(fd, ok);
    ok = ok && ::renameat(dir, tmp.c_str(), dir, leaf.c_str()) == 0;
    if (!ok) {
        (void)::unlinkat(dir, tmp.c_str(), 0);
        return fail("cannot write " + full + detail::full_disk(full, data.size()));
    }
    ::close(dir);
    return true;
}

std::string temp_sibling(std::string_view path) {
    static std::atomic<std::uint64_t> counter{0};
    return std::string(path) + ".tmp-" + std::to_string(::getpid()) + "-" + std::to_string(counter.fetch_add(1, std::memory_order_relaxed));
}

bool replace_file(std::string_view from, std::string_view to) {
    if (detail::refused_path(from, detail::FileUse::WriteLink)) return false;
    if (detail::refused_path(to, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(to)) { (void)remove_file(from); return detail::refuse_write(m, to, "replace"); }
    if (detail::newer_engine_wrote(to)) { (void)remove_file(from); return false; }
    JAGE_PROFILE_ZONE("file.replace", "platform");
    const std::string f(from), t(to);
    const int fd = detail::open_file(f.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    detail::flush_pause(to);
    const bool synced = detail::flush_file(fd);
    ::close(fd);
    if (!synced) { ::unlink(f.c_str()); return false; }
    ::chmod(f.c_str(), 0644);
    if (::rename(f.c_str(), t.c_str()) != 0) { ::unlink(f.c_str()); return false; }
    return true;
}

bool replace_flushed_file(std::string_view from, std::string_view to) {
    if (detail::refused_path(from, detail::FileUse::WriteLink)) return false;
    if (detail::refused_path(to, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(to)) { (void)remove_file(from); return detail::refuse_write(m, to, "replace"); }
    if (detail::newer_engine_wrote(to)) { (void)remove_file(from); return false; }
    JAGE_PROFILE_ZONE("file.replace", "platform");
    const std::string f(from), t(to);
    if (::rename(f.c_str(), t.c_str()) == 0) return true;
    ::unlink(f.c_str());
    return false;
}

bool write_text(std::string_view path, std::string_view text) {
    return write_file(path, std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
}

bool exists(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (const detail::MountHit m = detail::mounted(path)) { FileInfo info; return detail::mount_stat(m, info); }
    struct ::stat st{};
    return ::stat(std::string(path).c_str(), &st) == 0;
}

bool is_directory(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::mount_is_directory(m);
    struct ::stat st{};
    return ::stat(std::string(path).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

namespace {
std::atomic<bool (*)()> resolve_fault{nullptr};
// EINVAL from realpath with a path given is the moment a link on it is replaced; the next attempt sees the link in place
std::string realpath_settled(const char* path) {
    for (int attempt = 0; attempt < 64; ++attempt) {
        char* real = nullptr;
        if (bool (*fault)() = resolve_fault.load(std::memory_order_relaxed); fault != nullptr && fault()) errno = EINVAL;
        else real = ::realpath(path, nullptr);
        if (real != nullptr) {
            std::string out(real);
            std::free(real);
            return out;
        }
        if (errno != EINVAL) break;
    }
    return {};
}
}  // namespace

void detail::set_resolve_fault(bool (*fault)()) noexcept { resolve_fault.store(fault, std::memory_order_relaxed); }

std::string canonical_path(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return {};
    if (detail::mounted(path)) return {};
    return realpath_settled(std::string(path).c_str());
}

bool is_regular_file(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (detail::mounted(path)) return false;
    struct ::stat st{};
    return ::lstat(std::string(path).c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool is_link(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::LookLink)) return false;
    if (detail::mounted(path)) return false;
    struct ::stat st{};
    return ::lstat(std::string(path).c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}

std::string resolved_path(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return {};
    return canonical_path(path);
}

detail::EntryKind detail::entry_kind(std::string_view path) {
    struct ::stat st{};
    if (::lstat(std::string(path).c_str(), &st) == 0) return S_ISLNK(st.st_mode) ? EntryKind::Link : EntryKind::Plain;
    return errno == ENOENT || errno == ENOTDIR ? EntryKind::Missing : EntryKind::Unknown;
}

bool create_directory_link(std::string_view target, std::string_view link) {
    if (detail::refused_path(link, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(link)) return detail::refuse_write(m, link, "link");
    return ::symlink(std::string(target).c_str(), std::string(link).c_str()) == 0;
}

bool create_symlink(std::string_view target, std::string_view link) {
    if (detail::refused_path(link, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(link)) return detail::refuse_write(m, link, "link");
    return ::symlink(std::string(target).c_str(), std::string(link).c_str()) == 0;
}

bool read_directory_link(std::string_view link, std::string& target) {
    if (detail::refused_path(link, detail::FileUse::LookLink)) return false;
    target.clear();
    if (detail::mounted(link)) return false;
    std::string buf(256, '\0');
    for (;;) {
        const ::ssize_t n = ::readlink(std::string(link).c_str(), buf.data(), buf.size());
        if (n < 0) return false;
        if (static_cast<std::size_t>(n) < buf.size()) { target.assign(buf.data(), static_cast<std::size_t>(n)); return !target.empty(); }
        if (buf.size() >= 65536) return false;
        buf.resize(buf.size() * 2);
    }
}

bool remove_link(std::string_view link) {
    if (detail::refused_path(link, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(link)) return detail::refuse_write(m, link, "remove the link");
    if (const std::optional<bool> r = detail::route_remove(link, false)) return *r;
    detail::remove_pause(link);
    return ::unlink(std::string(link).c_str()) == 0;
}

bool retarget_directory_link(std::string_view target, std::string_view link) {
    if (detail::refused_path(link, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(link)) return detail::refuse_write(m, link, "link");
    if (!is_link(link) && exists(link)) return false;
    const std::string next = join(parent_path(link), "." + std::string(file_name(link)) + ".next-" + std::to_string(::getpid()));
    (void)::unlink(next.c_str());
    if (::symlink(std::string(target).c_str(), next.c_str()) != 0) return false;
    if (::rename(next.c_str(), std::string(link).c_str()) == 0) return true;
    (void)::unlink(next.c_str());
    return false;
}

bool free_disk_bytes(std::string_view path, std::uint64_t& out) {
    out = 0;
    struct statvfs v {};
    if (::statvfs(std::string(path).c_str(), &v) != 0) return false;
    out = static_cast<std::uint64_t>(v.f_bavail) * static_cast<std::uint64_t>(v.f_frsize);
    return true;
}

bool is_executable(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (detail::mounted(path)) return false;
    struct ::stat st{};
    return ::stat(std::string(path).c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & S_IXUSR) != 0;
}

bool stat(std::string_view path, FileInfo& out) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::mount_stat(m, out);
    return stat_beneath(path, path, out);
}
bool stat_with_change_time(std::string_view path, FileInfo& out) { return stat(path, out); }
namespace {
bool identity_of(const struct ::stat& st, FileIdentity& out) {
    if (!S_ISREG(st.st_mode)) return false;
    out.size = static_cast<std::uint64_t>(st.st_size);
#if defined(__APPLE__)
    out.modified_ns = static_cast<std::int64_t>(st.st_mtimespec.tv_sec) * 1000000000LL + st.st_mtimespec.tv_nsec;
    out.changed_ns = static_cast<std::int64_t>(st.st_ctimespec.tv_sec) * 1000000000LL + st.st_ctimespec.tv_nsec;
#else
    out.modified_ns = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
    out.changed_ns = static_cast<std::int64_t>(st.st_ctim.tv_sec) * 1000000000LL + st.st_ctim.tv_nsec;
#endif
    out.volume = static_cast<std::uint64_t>(st.st_dev);
    out.file = static_cast<std::uint64_t>(st.st_ino);
    return true;
}
bool fd_identity(int fd, FileIdentity& out) {
    struct ::stat st{};
    return ::fstat(fd, &st) == 0 && identity_of(st, out);
}
}  // namespace

bool file_identity(std::string_view path, FileIdentity& out) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    out = {};
    struct ::stat st{};
    return ::lstat(std::string(path).c_str(), &st) == 0 && identity_of(st, out);
}

bool read_file_identity(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out, FileIdentity& id) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    out.clear();
    id = {};
    if (detail::mounted(path)) return false;
    // O_NONBLOCK: a FIFO at the name cannot hold the open
    const int fd = detail::open_file(std::string(path).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    FileIdentity after;
    bool ok = fd_identity(fd, id) && id.size <= max_bytes;
    if (ok) {
        out.resize(static_cast<std::size_t>(id.size));
        std::size_t done = 0;
        while (ok && done < out.size()) {
            const ssize_t n = ::read(fd, out.data() + done, out.size() - done);
            if (n < 0) { ok = errno == EINTR; continue; }
            if (n == 0) break;
            done += static_cast<std::size_t>(n);
        }
        ok = ok && done == out.size() && fd_identity(fd, after) && after == id;
    }
    ::close(fd);
    if (!ok) {
        out.clear();
        id = {};
    }
    return ok;
}

bool stat_beneath(std::string_view path, std::string_view root, FileInfo& out) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (const detail::MountHit m = detail::mounted_beneath(path, root)) return detail::mount_stat(m, out);
    out = {};
    struct ::stat st{};
    if (::stat(std::string(path).c_str(), &st) != 0) return false;
    out.name = std::string(file_name(path));
    out.size = static_cast<std::uint64_t>(st.st_size);
#if defined(__APPLE__)
    out.modified_ns = static_cast<std::int64_t>(st.st_mtimespec.tv_sec) * 1000000000LL + st.st_mtimespec.tv_nsec;
    out.changed_ns = static_cast<std::int64_t>(st.st_ctimespec.tv_sec) * 1000000000LL + st.st_ctimespec.tv_nsec;
#else
    out.modified_ns = static_cast<std::int64_t>(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
    out.changed_ns = static_cast<std::int64_t>(st.st_ctim.tv_sec) * 1000000000LL + st.st_ctim.tv_nsec;
#endif
    out.directory = S_ISDIR(st.st_mode);
    return true;
}

bool create_directories(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::mount_is_directory(m) || detail::refuse_write(m, path, "create the directory");
    if (const std::optional<bool> r = detail::route_make(path)) return *r;
    std::string p = normalize_as_used(path);
    if (p.empty() || p == "." || p == "/") return true;
    for (std::size_t i = 1; i <= p.size(); ++i) {
        if (i == p.size() || p[i] == '/') {
            const std::string part = p.substr(0, i);
            if (!make_folder_at(AT_FDCWD, part.c_str(), 0755) && errno != EEXIST) return false;
        }
    }
    return is_directory(p);
}

bool reopen_own_folder(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::LookLink) || detail::mounted(path)) return false;
    const std::string p = normalize_as_used(path);
    struct ::stat st{};
    if (::lstat(p.c_str(), &st) != 0 || !born_closed(st) || detail::refused_path(path, detail::FileUse::Write)) return false;
    return give_owner_rights(AT_FDCWD, p.c_str(), born_closed);
}

bool remove_file(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "remove");
    if (const std::optional<bool> r = detail::route_remove(path, false)) return *r;
    detail::remove_pause(path);
    return ::unlink(std::string(path).c_str()) == 0;
}

HeldFolder::~HeldFolder() { close(); }

void HeldFolder::close() noexcept {
    if (handle_ != -1) ::close(static_cast<int>(handle_));
    handle_ = -1;
    path_.clear();
}

bool HeldFolder::open(std::string_view path, std::string& error) {
    if (detail::refused_path(path, detail::FileUse::Read)) { error = detail::outside_text(path); return false; }
    close();
    const std::string p(path);
    const int fd = detail::open_file(p.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) { error = "the folder " + detail::quoted(p) + (errno == ELOOP || errno == ENOTDIR ? " is a link or no folder" : " cannot be opened"); return false; }
    handle_ = fd;
    path_ = p;
    return true;
}

bool HeldFolder::same(std::string_view path) const {
    struct ::stat mine{}, now{};
    return handle_ != -1 && ::fstat(static_cast<int>(handle_), &mine) == 0 && ::stat(std::string(path).c_str(), &now) == 0 && S_ISDIR(now.st_mode) && mine.st_dev == now.st_dev && mine.st_ino == now.st_ino;
}

namespace {
// The folder `folder` ("a/b", empty: the root) below the open `root`, made where missing with `make`, never through a link; -1 with `error`.
int folder_below(int root, const std::string& root_path, std::string_view folder, bool make, std::string& error, bool* missing = nullptr) {
    int dir = ::fcntl(root, F_DUPFD_CLOEXEC, 0);
    if (dir < 0) { error = "the folder " + detail::quoted(root_path) + " cannot be opened"; return -1; }
    for (std::size_t i = 0; i < folder.size();) {
        const std::size_t j = std::min(folder.find('/', i), folder.size());
        const std::string part(folder.substr(i, j - i)), at = join(root_path, folder.substr(0, j));
        if (part.empty() || part == "." || part == "..") { ::close(dir); error = "path " + detail::quoted(folder) + " names no folder below " + detail::quoted(root_path); return -1; }
        int next = detail::open_file_at(dir, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (next < 0 && errno == ENOENT && make && (make_folder_at(dir, part.c_str(), 0755) || errno == EEXIST)) next = detail::open_file_at(dir, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        const bool linked = next < 0 && (errno == ELOOP || errno == ENOTDIR), gone = next < 0 && errno == ENOENT;
        ::close(dir);
        if (next < 0) {
            if (missing != nullptr) *missing = gone;
            error = "the folder " + detail::quoted(at) + (linked ? " is a link or no folder now" : " cannot be opened");
            return -1;
        }
        dir = next;
        i = j + 1;
    }
    return dir;
}

// The entry `name` of the open folder `parent` unlinked; a folder that refuses it is opened to its owner (0700) once, as remove_directory does.
bool unlink_entry(int parent, const char* name, int flags) {
    if (::unlinkat(parent, name, flags) == 0 || errno == ENOENT) return true;
    return errno == EACCES && ::fchmod(parent, 0700) == 0 && (::unlinkat(parent, name, flags) == 0 || errno == ENOENT);
}

// The folder `name` of `parent` given `mode`, never through a link; an older C library that refuses that gets a handle.
bool open_to_owner(int parent, const char* name, ::mode_t mode) {
    if (::fchmodat(parent, name, mode, AT_SYMLINK_NOFOLLOW) == 0) return true;
#if defined(__linux__)
    if (errno != ENOTSUP && errno != EOPNOTSUPP) return false;
    const int fd = detail::open_file_at(parent, name, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    const bool ok = ::chmod(("/proc/self/fd/" + std::to_string(fd)).c_str(), mode) == 0;
    ::close(fd);
    return ok;
#else
    return false;
#endif
}

// Adds its owner's rights to the folder `name` of `parent` while it is as `wanted` says, for nobody else and never through a link.
bool give_owner_rights(int parent, const char* name, bool (*wanted)(const struct ::stat&)) {
    struct ::stat st{};
    if (::fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) != 0 || !wanted(st)) return false;
    const int fd = detail::open_file_at(parent, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == EACCES && open_to_owner(parent, name, (st.st_mode & 07777) | 0700);
    const bool ok = ::fstat(fd, &st) == 0 && wanted(st) && ::fchmod(fd, (st.st_mode & 07777) | 0700) == 0;
    ::close(fd);
    return ok;
}

// mkdirat whose folder keeps its owner's rights when another library narrows the process's file mode mask at that moment.
bool make_folder_at(int parent, const char* name, ::mode_t mode) {
    if (::mkdirat(parent, name, mode) != 0) return false;
    (void)give_owner_rights(parent, name, lacks_owner_rights);
    return true;
}

// The entries of a folder one by one; whole() afterwards: the folder opened, the end came and no read error.
class Entries {
public:
    explicit Entries(std::string_view path) : path_(path), dir_(detail::open_directory(path_.c_str())), error_(dir_ == nullptr ? errno : 0) {}
    // The open folder `folder` through a descriptor of the listing's own; `path` is its name.
    Entries(int folder, std::string_view path) : path_(path) {
        const int own = ::fcntl(folder, F_DUPFD_CLOEXEC, 0);
        if (own >= 0) dir_ = detail::open_directory(own);
        if (dir_ == nullptr) error_ = errno;
        if (dir_ == nullptr && own >= 0) ::close(own);
    }
    ~Entries() { if (dir_ != nullptr) (void)::closedir(dir_); }
    Entries(const Entries&) = delete;
    Entries& operator=(const Entries&) = delete;
    [[nodiscard]] bool opened() const noexcept { return dir_ != nullptr; }
    [[nodiscard]] bool whole() const noexcept { return error_ == 0; }
    [[nodiscard]] int error() const noexcept { return error_; }
    const dirent* next() {
        if (dir_ == nullptr) return nullptr;
        while (const dirent* e = detail::next_entry(dir_)) {
            const std::string_view name(e->d_name);
            if (name == "." || name == "..") continue;
            if (given_ && detail::listing_breaks(path_)) { error_ = EIO; return nullptr; }
            given_ = true;
            return e;
        }
        error_ = errno;
        return nullptr;
    }

private:
    std::string path_;
    DIR* dir_ = nullptr;
    int error_ = 0;
    bool given_ = false;
};
// Every name of the folder, and 0; the error of a listing that did not begin or broke off, whose names are not all of them.
int all_names(Entries&& entries, std::vector<std::string>& names) {
    names.clear();
    while (const dirent* e = entries.next()) names.emplace_back(e->d_name);
    return entries.error();
}

// The tree `name` in the open folder `parent` removed, each link as itself: every folder is opened from its parent without following a link.
bool remove_tree_at(int parent, const std::string& name, const std::string& at, std::string& error) {
    int dir = detail::open_file_at(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    // a folder its owner may not read is opened to the owner first
    if (dir < 0 && errno == EACCES && open_to_owner(parent, name.c_str(), 0700)) dir = detail::open_file_at(parent, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (dir < 0) {
        if (errno == ENOENT) return true;
        if ((errno == ELOOP || errno == ENOTDIR) && unlink_entry(parent, name.c_str(), 0)) return true;
        error = "cannot remove " + detail::quoted(at);
        return false;
    }
    std::vector<std::string> names;
    if (const int err = all_names(Entries(dir, at), names); err != 0) {
        ::close(dir);
        error = "cannot list " + detail::quoted(at) + ": " + system_words(err);
        return false;
    }
    bool ok = true;
    for (const std::string& n : names) ok = ok && remove_tree_at(dir, n, join(at, n), error);
    ::close(dir);
    if (ok && !unlink_entry(parent, name.c_str(), AT_REMOVEDIR)) { error = "cannot remove " + detail::quoted(at); return false; }
    return ok;
}
}  // namespace

bool HeldFolder::remove_below(std::string_view relative, std::string& error, bool folder) const {
    const std::string full = join(path_, relative), name = "path " + detail::quoted(relative);
    if (handle_ == -1) { error = name + ": no folder is held"; return false; }
    if (detail::refused_path(full, detail::FileUse::WriteLink)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "remove");
    detail::remove_pause(full);
    std::string_view on_the_way;
    std::string leaf, why;
    if (!detail::split_below(relative, on_the_way, leaf)) { error = name + " names no entry below " + detail::quoted(path_); return false; }
    const int dir = folder_below(static_cast<int>(handle_), path_, on_the_way, false, why);
    if (dir < 0) { error = name + ": " + why; return false; }
    const bool removed = ::unlinkat(dir, leaf.c_str(), folder ? AT_REMOVEDIR : 0) == 0;
    ::close(dir);
    if (!removed) error = "cannot remove " + detail::quoted(full) + (folder ? ": no empty folder" : ": no file or link");
    return removed;
}

bool HeldFolder::write_below(std::string_view relative, std::span<const std::uint8_t> data, std::string& error, bool executable) const {
    const std::string full = join(path_, relative), name = "path " + detail::quoted(relative);
    if (handle_ == -1) { error = name + ": no folder is held"; return false; }
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "write");
    if (std::string newer; detail::newer_engine_wrote(full, &newer)) { error = full + ": " + newer; return false; }
    JAGE_PROFILE_ZONE("file.write", "platform");
    detail::write_pause(full);
    std::string_view on_the_way;
    std::string leaf, why;
    if (!detail::split_below(relative, on_the_way, leaf)) { error = name + " names no file"; return false; }
    const int dir = folder_below(static_cast<int>(handle_), path_, on_the_way, true, why);
    if (dir < 0) { error = name + ": " + why; return false; }
    const std::string tmp = temp_sibling(leaf);
    const int fd = detail::open_file_at(dir, tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    bool ok = fd >= 0 && write_all(fd, data.data(), data.size()) && ::fchmod(fd, executable ? 0755 : 0644) == 0 && detail::flush_file(fd);
    if (fd >= 0) ok = detail::close_written(fd, ok);
    ok = ok && ::renameat(dir, tmp.c_str(), dir, leaf.c_str()) == 0;
    const detail::KeepSystemError keep;
    if (!ok && fd >= 0) (void)::unlinkat(dir, tmp.c_str(), 0);
    ::close(dir);
    if (!ok) error = "cannot write " + full + detail::full_disk(full, data.size());
    return ok;
}

bool HeldFolder::create_below(std::string_view relative, std::span<const std::uint8_t> data, bool& there, std::string& error) const {
    const std::string full = join(path_, relative), name = "path " + detail::quoted(relative);
    there = false;
    if (handle_ == -1) { error = name + ": no folder is held"; return false; }
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "create");
    detail::write_pause(full);
    std::string_view on_the_way;
    std::string leaf, why;
    if (!detail::split_below(relative, on_the_way, leaf)) { error = name + " names no file"; return false; }
    const int dir = folder_below(static_cast<int>(handle_), path_, on_the_way, true, why);
    if (dir < 0) { error = name + ": " + why; return false; }
    const int fd = detail::open_file_at(dir, leaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
    there = fd < 0 && errno == EEXIST;
    bool ok = fd >= 0 && write_all(fd, data.data(), data.size()) && detail::flush_file(fd);
    if (fd >= 0) ok = detail::close_written(fd, ok);
    if (fd >= 0 && !ok) (void)::unlinkat(dir, leaf.c_str(), 0);
    ::close(dir);
    if (!ok) error = "cannot create " + full + (there ? ": something is at its name" : detail::full_disk(full, data.size()));
    return ok;
}

bool HeldFolder::copy_below(std::string_view from, std::string_view relative, bool& there, bool* cloned, std::string& error) const {
    if (detail::refused_path(from, detail::FileUse::Read)) { error = detail::outside_text(from); return false; }
    const std::string full = join(path_, relative), name = "path " + detail::quoted(relative), source(from);
    there = false;
    if (cloned != nullptr) *cloned = false;
    if (handle_ == -1) { error = name + ": no folder is held"; return false; }
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "copy");
    detail::write_pause(full);
    std::string_view on_the_way;
    std::string leaf, why;
    if (!detail::split_below(relative, on_the_way, leaf)) { error = name + " names no file"; return false; }
    if (detail::mounted(from)) {
        std::vector<std::uint8_t> bytes;
        if (!read_file(from, bytes)) { error = "cannot read " + source; return false; }
        return create_below(relative, bytes, there, error);
    }
    const int in = detail::open_file(source.c_str(), O_RDONLY | O_CLOEXEC);
    struct ::stat st{};
    if (in < 0 || ::fstat(in, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (in >= 0) ::close(in);
        error = "cannot read " + source;
        return false;
    }
    const int dir = folder_below(static_cast<int>(handle_), path_, on_the_way, true, why);
    if (dir < 0) { ::close(in); error = name + ": " + why; return false; }
    bool ok = false, done = false;
#if defined(__APPLE__)
    // a clone shares the blocks; the name must be free, a dangling link included
    if (::fclonefileat(in, dir, leaf.c_str(), 0) == 0) {
        if (cloned != nullptr) *cloned = true;
        const int fd = detail::open_file_at(dir, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        struct ::stat cst{};
        ok = fd >= 0 && ::fstat(fd, &cst) == 0 && ((cst.st_flags & kLockFlags) == 0 || ::fchflags(fd, cst.st_flags & ~kLockFlags) == 0) && ::fchmod(fd, st.st_mode & 0777) == 0 && detail::flush_file(fd);
        if (fd >= 0) ::close(fd);
        done = true;
    } else if (errno == EEXIST) {
        there = done = true;
    }
#endif
    if (!done) {
        const int out = detail::open_file_at(dir, leaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        there = out < 0 && errno == EEXIST;
        ok = out >= 0;
#if defined(FICLONE)
        if (ok && ::ioctl(out, FICLONE, in) == 0) {
            if (cloned != nullptr) *cloned = true;
            done = true;
        }
#endif
        std::vector<std::uint8_t> part(ok && !done ? std::size_t{1} << 20 : std::size_t{0});
        while (ok && !done) {
            const ssize_t n = ::read(in, part.data(), part.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = n == 0; break; }
            ok = write_all(out, part.data(), static_cast<std::size_t>(n));
        }
        ok = ok && ::fchmod(out, st.st_mode & 0777) == 0 && detail::flush_file(out);
        if (out >= 0) ok = detail::close_written(out, ok);
    }
    if (!ok && !there) (void)::unlinkat(dir, leaf.c_str(), 0);
    ::close(in);
    ::close(dir);
    if (!ok) error = "cannot copy " + source + " to " + full + (there ? ": something is at its name" : detail::full_disk(full, static_cast<std::uint64_t>(st.st_size)));
    return ok;
}

bool HeldFolder::make_below(std::string_view relative, std::string& error) const {
    if (handle_ == -1) { error = "path " + detail::quoted(relative) + ": no folder is held"; return false; }
    std::string why;
    const int dir = folder_below(static_cast<int>(handle_), path_, relative, true, why);
    if (dir < 0) { error = "path " + detail::quoted(relative) + ": " + why; return false; }
    ::close(dir);
    return true;
}

bool HeldFolder::mark_executable_below(std::string_view relative, std::string& error) const {
    const std::string full = join(path_, relative), name = "path " + detail::quoted(relative);
    if (handle_ == -1) { error = name + ": no folder is held"; return false; }
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "mark executable");
    std::string_view on_the_way;
    std::string leaf, why;
    if (!detail::split_below(relative, on_the_way, leaf)) { error = name + " names no file"; return false; }
    const int dir = folder_below(static_cast<int>(handle_), path_, on_the_way, false, why);
    if (dir < 0) { error = name + ": " + why; return false; }
    const int fd = detail::open_file_at(dir, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    const bool linked = fd < 0 && errno == ELOOP;
    ::close(dir);
    const bool marked = fd >= 0 && ::fchmod(fd, 0755) == 0;
    if (fd >= 0) ::close(fd);
    if (!marked) error = "cannot mark " + full + " executable" + (linked ? ": it is a link" : "");
    return marked;
}

bool HeldFolder::remove_tree_below(std::string_view relative, std::string& error) const {
    const std::string full = join(path_, relative), name = "path " + detail::quoted(relative);
    if (handle_ == -1) { error = name + ": no folder is held"; return false; }
    if (detail::refused_path(full, detail::FileUse::WriteLink)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "remove");
    JAGE_PROFILE_ZONE("file.remove-tree", "platform");
    detail::remove_pause(full);
    std::string_view on_the_way;
    std::string leaf, why;
    if (!detail::split_below(relative, on_the_way, leaf)) { error = name + " names no entry below " + detail::quoted(path_); return false; }
    bool missing = false;
    const int dir = folder_below(static_cast<int>(handle_), path_, on_the_way, false, why, &missing);
    if (dir < 0) {
        if (missing) return true;
        error = name + ": " + why;
        return false;
    }
    const bool removed = remove_tree_at(dir, leaf, full, error);
    ::close(dir);
    return removed;
}

bool remove_directory(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "remove the directory");
    if (const std::optional<bool> r = detail::route_remove_tree(path)) return *r;
    JAGE_PROFILE_ZONE("file.remove-tree", "platform");
    if (is_link(path)) return remove_link(path);  // the link goes, never what it points to
    const std::string p(path);
    std::vector<std::string> names;
    int err = all_names(Entries(path), names);
    // a folder its owner may not read is opened to the owner first
    if (err == EACCES && ::chmod(p.c_str(), 0700) == 0) err = all_names(Entries(path), names);
    if (err != 0) return false;
    for (const std::string& name : names) {
        const std::string child = join(path, name);
        struct ::stat st{};
        if (::lstat(child.c_str(), &st) != 0) {
            if (errno == ENOENT) continue;
            return false;
        }
        if (S_ISLNK(st.st_mode)) {
            if (!remove_link(child) && (::chmod(p.c_str(), 0700) != 0 || !remove_link(child))) return false;
        } else if (S_ISDIR(st.st_mode)) {
            if (!remove_directory(child)) {
                if (::chmod(p.c_str(), 0700) != 0 || !remove_directory(child)) return false;
            }
        } else if (!remove_file(child)) {
            if (::chmod(p.c_str(), 0700) != 0 || !remove_file(child)) return false;
        }
    }
    if (::rmdir(p.c_str()) == 0) return true;
    return ::chmod(p.c_str(), 0700) == 0 && ::rmdir(p.c_str()) == 0;
}

bool remove_empty_directory(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::WriteLink)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "remove the directory");
    if (const std::optional<bool> r = detail::route_remove(path, true)) return *r;
    std::string p(path);
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    if (p.empty() || is_link(p)) return false;
    return ::rmdir(p.c_str()) == 0;
}

bool rename(std::string_view from, std::string_view to, std::string* error) {
    if (detail::refused_path(from, detail::FileUse::WriteLink)) { if (error != nullptr) *error = detail::outside_text(from); return false; }
    if (detail::refused_path(to, detail::FileUse::WriteLink)) { if (error != nullptr) *error = detail::outside_text(to); return false; }
    if (const detail::MountHit m = detail::mounted(from)) {
        if (error != nullptr) *error = "read-only mount renaming " + std::string(from) + " to " + std::string(to);
        return detail::refuse_write(m, from, "rename");
    }
    if (const detail::MountHit m = detail::mounted(to)) {
        if (error != nullptr) *error = "read-only mount renaming " + std::string(from) + " to " + std::string(to);
        return detail::refuse_write(m, to, "rename onto");
    }
    if (std::string newer; detail::newer_engine_wrote(to, &newer)) {
        if (error != nullptr) *error = std::string(to) + ": " + newer;
        return false;
    }
    if (::rename(std::string(from).c_str(), std::string(to).c_str()) == 0) return true;
    const int err = errno;
    if (error != nullptr) *error = std::string(std::strerror(err)) + " (errno " + std::to_string(err) + ") renaming " + std::string(from) + " to " + std::string(to);
    return false;
}

bool rename_new(std::string_view from, std::string_view to, bool* exists_out, std::string* error) {
    if (detail::refused_path(from, detail::FileUse::WriteLink)) { if (error != nullptr) *error = detail::outside_text(from); return false; }
    if (detail::refused_path(to, detail::FileUse::WriteLink)) { if (error != nullptr) *error = detail::outside_text(to); return false; }
    if (exists_out != nullptr) *exists_out = false;
    if (detail::mounted(from) || detail::mounted(to)) return rename(from, to, error);
    const std::string f(from), t(to);
#if defined(__APPLE__)
    int rc = ::renamex_np(f.c_str(), t.c_str(), RENAME_EXCL);
#elif defined(SYS_renameat2) && !defined(__ANDROID__)
    int rc = static_cast<int>(::syscall(SYS_renameat2, AT_FDCWD, f.c_str(), AT_FDCWD, t.c_str(), 1u));  // RENAME_NOREPLACE
#else
    int rc = -1;
    errno = ENOSYS;
#endif
    if (rc != 0 && (errno == ENOTSUP || errno == EINVAL || errno == ENOSYS)) {
        // a volume without the exclusive rename: looked at, then renamed
        struct ::stat st{};
        if (::lstat(t.c_str(), &st) == 0) errno = EEXIST;
        else rc = ::rename(f.c_str(), t.c_str());
    }
    if (rc == 0) return true;
    const int err = errno;
    if (exists_out != nullptr) *exists_out = err == EEXIST || err == ENOTEMPTY;
    if (error != nullptr) *error = std::string(std::strerror(err)) + " (errno " + std::to_string(err) + ") renaming " + f + " to " + t;
    return false;
}
bool copy_file(std::string_view from, std::string_view to, bool* cloned) {
    if (detail::refused_path(from, detail::FileUse::Read)) return false;
    if (detail::refused_path(to, detail::FileUse::Write)) return false;
    if (cloned != nullptr) *cloned = false;
    if (const std::optional<bool> r = detail::route_copy(from, to, cloned)) return *r;
    const std::string f(from), t(to);
#if defined(__APPLE__)
    if (!detail::mounted(from) && !detail::mounted(to) && ::clonefile(f.c_str(), t.c_str(), CLONE_NOFOLLOW) == 0) {
        if (cloned != nullptr) *cloned = true;
        struct ::stat cst{};
        const bool free = ::lstat(t.c_str(), &cst) == 0 && ((cst.st_flags & kLockFlags) == 0 || ::lchflags(t.c_str(), cst.st_flags & ~kLockFlags) == 0);
        const bool masked = free && ((cst.st_mode & 07000) == 0 || ::fchmodat(AT_FDCWD, t.c_str(), cst.st_mode & 0777, AT_SYMLINK_NOFOLLOW) == 0);
        const int fd = detail::open_file(t.c_str(), O_RDONLY | O_CLOEXEC);
        detail::flush_pause(to);
        const bool synced = masked && fd >= 0 && detail::flush_file(fd);
        if (fd >= 0) ::close(fd);
        if (!synced) ::unlink(t.c_str());
        return synced;
    }
#endif
    const int in = detail::open_file(f.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return false;
    struct ::stat st{};
    const int out = ::fstat(in, &st) == 0 && S_ISREG(st.st_mode) ? detail::open_file(t.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600) : -1;
    if (out < 0) { ::close(in); return false; }
    bool ok = false;
#if defined(FICLONE)
    if (::ioctl(out, FICLONE, in) == 0) { ok = true; if (cloned != nullptr) *cloned = true; }
#endif
    if (!ok) {
        std::vector<std::uint8_t> part(std::size_t{1} << 20);
        for (ok = true; ok;) {
            const ssize_t n = ::read(in, part.data(), part.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = n == 0; break; }
            ok = write_all(out, part.data(), static_cast<std::size_t>(n));
        }
    }
    detail::flush_pause(to);
    ok = ok && ::fchmod(out, st.st_mode & 0777) == 0 && detail::flush_file(out);
    ::close(in);
    ok = detail::close_written(out, ok);
    if (ok) return true;
    ::unlink(t.c_str());
    return detail::refuse_full_disk(t, static_cast<std::uint64_t>(st.st_size));
}
bool clones_files(std::string_view folder) {
#if defined(__APPLE__)
    struct ::statfs fs{};
    return ::statfs(std::string(folder).c_str(), &fs) == 0 && std::string_view(fs.f_fstypename) == "apfs";
#elif defined(__linux__)
    struct ::statfs fs{};
    return ::statfs(std::string(folder).c_str(), &fs) == 0 && static_cast<std::uint32_t>(fs.f_type) == 0x9123683Eu;  // Btrfs
#else
    (void)folder;
    return false;
#endif
}
bool on_local_volume(std::string_view path) {
#if defined(__APPLE__)
    struct ::statfs fs{};
    return ::statfs(std::string(path).c_str(), &fs) == 0 && (fs.f_flags & MNT_LOCAL) != 0;
#elif defined(__linux__)
    struct ::statfs fs{};
    if (::statfs(std::string(path).c_str(), &fs) != 0) return false;
    switch (static_cast<std::uint32_t>(fs.f_type)) {
        case 0x6969u: case 0x517Bu: case 0xFF534D42u: case 0xFE534D42u: case 0x01021997u: case 0x00C36400u: case 0x65735546u: return false;  // NFS, SMB, CIFS, SMB2, 9P, Ceph, FUSE
        default: return true;
    }
#else
    (void)path;
    return false;
#endif
}
bool sync_file(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    const int fd = detail::open_file(std::string(path).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    detail::flush_pause(path);
#if defined(__APPLE__)
    int full = -1;
    do full = interrupted("F_FULLFSYNC") ? -1 : ::fcntl(fd, F_FULLFSYNC); while (full == -1 && errno == EINTR);
    const bool ok = full != -1 || detail::flush_file(fd);  // a volume without the full flush has the plain one
#else
    const bool ok = detail::flush_file(fd);
#endif
    ::close(fd);
    return ok;
}
bool writable(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    return !detail::mounted(path) && ::access(std::string(path).c_str(), is_directory(path) ? W_OK | X_OK : W_OK) == 0;
}
std::uint32_t file_mode(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return 0;
    struct ::stat st{}; return ::stat(std::string(path).c_str(), &st) == 0 ? static_cast<std::uint32_t>(st.st_mode & 07777) : 0;
}
bool set_file_mode(std::string_view path, std::uint32_t mode) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    return !detail::mounted(path) && ::chmod(std::string(path).c_str(), static_cast<mode_t>(mode)) == 0;
}

namespace {
// Once per path and run: what could not be looked at, and what a person does about it.
void tell_unseen(const std::string& entry, bool link, int err) {
    static std::mutex mutex;
    static auto& told = *new std::set<std::string, std::less<>>;
    {
        const std::lock_guard lock(mutex);
        if (!told.insert(entry).second) return;
    }
    const std::string why = err != 0 ? ": " + std::string(std::strerror(err)) : std::string();
    core::emit(core::Severity::Warning, "platform",
               link ? "the target of the link " + entry + " cannot be looked at" + why + ". The link is left out: allow this program to read the target, or remove the link"
                    : entry + " could not be looked at" + why + ". Its folder counts as not read to its end: try again, and if it stays, allow this program to open the folder");
}
// Whether a listing is whole without a name that gave no data, asked once more: the file is gone, the link leads to nothing or where nobody may look, or the confinement keeps it from the caller.
bool rightly_left_out(const std::string& entry, std::string_view name, std::vector<std::string>* unseen) {
    if (detail::refused_path(entry, detail::FileUse::Look)) return true;
    struct ::stat st{};
    const int err = ::stat(entry.c_str(), &st) == 0 ? 0 : errno;
    if (err == ENOENT || err == ENOTDIR || err == ELOOP) return true;
    const bool link = err != 0 && detail::entry_kind(entry) == detail::EntryKind::Link;
    tell_unseen(entry, link, err);
    if (link && unseen != nullptr) unseen->emplace_back(name);
    return link;
}
}  // namespace

bool detail::list_names(std::string_view path, std::vector<FileInfo>& out) {
    out.clear();
    if (refused_path(path, FileUse::Read)) return false;
    if (const MountHit m = mounted(path)) return m.tree->list(m.relative, out);
    Entries entries(path);
    if (!entries.opened()) return false;
    while (const dirent* e = entries.next()) {
        FileInfo info;
        if (e->d_type == DT_UNKNOWN || e->d_type == DT_LNK) {
            if (!platform::stat(join(path, e->d_name), info)) continue;
        } else {
            info.name = e->d_name;
            info.directory = e->d_type == DT_DIR;
        }
        out.push_back(std::move(info));
    }
    return entries.whole();
}

bool list_directory(std::string_view path, std::vector<FileInfo>& out, std::vector<std::string>* unseen) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (const detail::MountHit m = detail::mounted(path)) { out.clear(); return m.tree->list(m.relative, out); }
    return list_directory_beneath(path, {}, out, unseen);
}
bool list_directory_all(std::string_view path, std::vector<FileInfo>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (detail::mounted(path)) return list_directory(path, out);
    out.clear();
    Entries entries(path);
    if (!entries.opened()) return false;
    bool known = true;
    while (const dirent* e = entries.next()) {
        const std::string_view name(e->d_name);
        FileInfo info;
        const std::string entry = join(path, name);
        if (!detail::look_fails(entry) && stat(entry, info)) {
            const detail::EntryKind k = e->d_type == DT_UNKNOWN ? detail::entry_kind(entry) : detail::EntryKind::Plain;
            info.link = e->d_type == DT_LNK || k == detail::EntryKind::Link || k == detail::EntryKind::Unknown;
        } else if (detail::entry_kind(entry) == detail::EntryKind::Link) {
            info.name = std::string(name);
            info.link = true;
        } else {
            known = rightly_left_out(entry, name, nullptr) && known;
            continue;
        }
        out.push_back(std::move(info));
    }
    std::sort(out.begin(), out.end(), [](const FileInfo& a, const FileInfo& b) { return a.name < b.name; });
    return entries.whole() && known;
}
bool list_directory_beneath(std::string_view path, std::string_view root, std::vector<FileInfo>& out, std::vector<std::string>* unseen) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (const detail::MountHit m = root.empty() ? detail::mounted(path) : detail::mounted_beneath(path, root)) { out.clear(); return m.tree->list(m.relative, out); }
    JAGE_PROFILE_ZONE("file.list", "platform");
    out.clear();
    Entries entries(path);
    if (!entries.opened()) return false;
    bool known = true;
    while (const dirent* e = entries.next()) {
        const std::string_view name(e->d_name);
        FileInfo info;
        const std::string entry = join(path, name);
        if (detail::look_fails(entry) || !(root.empty() ? stat(entry, info) : stat_beneath(entry, root, info))) {
            known = rightly_left_out(entry, name, unseen) && known;
            continue;
        }
        // the listing's own type; a file system that does not give one is asked once, and one that cannot say counts as a link
        if (e->d_type == DT_LNK) info.link = true;
        else if (e->d_type == DT_UNKNOWN) { const detail::EntryKind k = detail::entry_kind(entry); info.link = k == detail::EntryKind::Link || k == detail::EntryKind::Unknown; }
        out.push_back(std::move(info));
    }
    std::sort(out.begin(), out.end(), [](const FileInfo& a, const FileInfo& b) { return a.name < b.name; });
    return entries.whole() && known;
}

bool set_executable(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "mark executable");
    if (const std::optional<bool> r = detail::route_executable(path)) return *r;
    return ::chmod(std::string(path).c_str(), 0755) == 0;
}

bool set_read_only(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "make read-only");
    struct ::stat st{};
    const std::string p(path);
    return ::stat(p.c_str(), &st) == 0 && ::chmod(p.c_str(), static_cast<mode_t>(st.st_mode & 07555)) == 0;
}

bool set_owner_only(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "restrict");
    struct ::stat st{};
    const std::string p(path);
    return ::stat(p.c_str(), &st) == 0 && ::chmod(p.c_str(), S_ISDIR(st.st_mode) ? 0700 : 0600) == 0;
}

namespace {
// Apple file systems check an extended access list before the mode bits: any entry may grant others what 0600 or 0700 denies.
bool has_access_entries(int fd) {
#if defined(__APPLE__)
    acl_t acl = ::acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
    if (acl == nullptr) return errno != ENOENT && errno != ENOTSUP && errno != EOPNOTSUPP;
    acl_entry_t entry{};
    const bool any = ::acl_get_entry(acl, ACL_FIRST_ENTRY, &entry) == 0;
    ::acl_free(acl);
    return any;
#else
    (void)fd;
    return false;
#endif
}
}  // namespace

bool is_owner_only(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    if (detail::mounted(path)) return false;
    const int fd = detail::open_file(std::string(path).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return false;
    struct ::stat st{};
    const bool ok = ::fstat(fd, &st) == 0 && (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) && st.st_uid == ::geteuid() && (st.st_mode & 077) == 0 &&
                    !has_access_entries(fd);
    ::close(fd);
    return ok;
}

bool owned_by_another(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look) || detail::mounted(path)) return false;
    struct ::stat st{};
    return ::lstat(std::string(path).c_str(), &st) == 0 && st.st_uid != ::geteuid();
}

std::string process_user_sid() { return {}; }

bool read_owner_only_bounded(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    if (detail::mounted(path)) return false;
    const int fd = detail::open_file(std::string(path).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    struct ::stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_uid != ::geteuid() || (st.st_mode & 077) != 0 || st.st_size < 0 ||
        static_cast<std::uint64_t>(st.st_size) > max_bytes || has_access_entries(fd)) {
        ::close(fd);
        return false;
    }
    out.resize(static_cast<std::size_t>(st.st_size));
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t n = ::read(fd, out.data() + done, out.size() - done);
        if (n < 0) { if (errno == EINTR) continue; ::close(fd); wipe(out); return false; }
        if (n == 0) break;
        done += static_cast<std::size_t>(n);
    }
    ::close(fd);
    out.resize(done);
    return true;
}

namespace {
// The fault of a key file's descriptor or name: owner, names, then access for others.
KeyFileFault key_fault(int fd, const struct ::stat& st, KeyFileCheck* check) {
    if (!S_ISREG(st.st_mode)) return KeyFileFault::NotRegular;
    if (st.st_uid != ::geteuid()) {
        if (check != nullptr) {
            check->owner = std::to_string(st.st_uid);
            check->user = std::to_string(::geteuid());
        }
        return KeyFileFault::Owner;
    }
    if (st.st_nlink > 1) return KeyFileFault::Names;
    if ((st.st_mode & 077) != 0 || (fd >= 0 && has_access_entries(fd))) return KeyFileFault::Open;
    return KeyFileFault::None;
}
}  // namespace

KeyFileCheck check_key_file(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) { KeyFileCheck outside; outside.fault = KeyFileFault::Missing; return outside; }
    KeyFileCheck c;
    if (detail::mounted(path)) { c.fault = KeyFileFault::NotRegular; return c; }
    const std::string p(path);
    struct ::stat st{};
    if (::lstat(p.c_str(), &st) != 0) { c.fault = KeyFileFault::Missing; return c; }
    if (S_ISLNK(st.st_mode)) { c.fault = KeyFileFault::Link; return c; }
    // owner and mode from the name, since a file of another owner may not open at all; the access list from the descriptor
    c.fault = key_fault(-1, st, &c);
    if (c.fault != KeyFileFault::None) return c;
    const int fd = detail::open_file(p.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { c.fault = KeyFileFault::Open; return c; }
    c.fault = ::fstat(fd, &st) == 0 ? key_fault(fd, st, &c) : KeyFileFault::Open;
    ::close(fd);
    return c;
}

bool is_key_file(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    return check_key_file(path).fault == KeyFileFault::None;
}

bool read_key_file(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    wipe(out);
    if (detail::mounted(path)) return false;
    const int fd = detail::open_file(std::string(path).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    struct ::stat st{};
    if (::fstat(fd, &st) != 0 || key_fault(fd, st, nullptr) != KeyFileFault::None || st.st_size < 0 || static_cast<std::uint64_t>(st.st_size) > max_bytes) {
        ::close(fd);
        return false;
    }
    out.resize(static_cast<std::size_t>(st.st_size));
    std::size_t done = 0;
    while (done < out.size()) {
        const ssize_t n = ::read(fd, out.data() + done, out.size() - done);
        if (n < 0) { if (errno == EINTR) continue; ::close(fd); wipe(out); return false; }
        if (n == 0) break;
        done += static_cast<std::size_t>(n);
    }
    ::close(fd);
    out.resize(done);
    return true;
}

bool detail::create_private_directory(std::string_view path, bool& taken) {
    taken = false;
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "create the directory");
    if (make_folder_at(AT_FDCWD, std::string(path).c_str(), 0700)) return true;
    taken = errno == EEXIST;
    return false;
}
bool create_private_directories(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "create the directory");
    const detail::PathChecked parents;
    const std::string p = normalize_as_used(path);
    const std::string parent(parent_path(p));
    if (!parent.empty() && parent != p && !create_directories(parent)) return false;
    if (!make_folder_at(AT_FDCWD, p.c_str(), 0700) && errno != EEXIST) return false;
    // the folder itself, never what a link at its name points to, is checked and narrowed
    const int fd = detail::open_file(p.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    struct ::stat st{};
    bool ok = ::fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == ::geteuid() && !has_access_entries(fd);
    if (ok && (st.st_mode & 077) != 0) ok = ::fchmod(fd, 0700) == 0;
    ::close(fd);
    return ok;
}

namespace {
bool write_all(int fd, const std::uint8_t* data, std::size_t size) {
    std::size_t done = 0;
    while (done < size) {
        const ssize_t n = ::write(fd, data + done, size - done);
        if (n < 0) { if (errno == EINTR) continue; return false; }
        done += static_cast<std::size_t>(n);
    }
    return true;
}
}  // namespace

bool create_exclusive(std::string_view path, std::span<const std::uint8_t> data, bool* exists_out, bool sync) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) { if (exists_out != nullptr) *exists_out = false; return detail::refuse_write(m, path, "create"); }
    if (const std::optional<bool> r = detail::route_create(path, data, exists_out)) return *r;
    JAGE_PROFILE_ZONE("file.create-exclusive", "platform");
    if (exists_out != nullptr) *exists_out = false;
    const std::string p(path);
    const int fd = detail::open_file(p.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) {
        if (exists_out != nullptr) *exists_out = errno == EEXIST;
        return false;
    }
    if (sync) detail::flush_pause(path);
    const bool ok = write_all(fd, data.data(), data.size()) && (!sync || detail::flush_file(fd));
    if (!detail::close_written(fd, ok, sync)) { ::unlink(p.c_str()); return false; }
    return true;
}

bool create_private(std::string_view path, std::span<const std::uint8_t> data) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "create");
    const std::string p(path);
    // O_EXCL refuses any name that is there, a dangling link included; O_NOFOLLOW where O_EXCL is not honoured
    const int fd = detail::open_file(p.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    // an entry handed on by the folder is refused before the first byte, since a reader may already hold the file open
    const bool ok = !has_access_entries(fd) && ::fchmod(fd, 0600) == 0 && write_all(fd, data.data(), data.size()) && detail::flush_file(fd);
    if (!detail::close_written(fd, ok)) { ::unlink(p.c_str()); return false; }
    return true;
}

bool sync_directory(std::string_view path) {
    const int fd = detail::open_file(std::string(path).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    detail::flush_pause(path);
    const bool ok = detail::flush_file(fd) || errno == EINVAL || errno == ENOTSUP || errno == ENOTTY;  // a volume that flushes no folders has done what it can
    ::close(fd);
    return ok;
}

bool touch_modified_time(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (detail::mounted(path)) return false;
    return ::utimensat(AT_FDCWD, std::string(path).c_str(), nullptr, 0) == 0;
}

bool set_modified_time(std::string_view path, std::int64_t modified_ns) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    if (detail::mounted(path)) return false;
    std::int64_t sec = modified_ns / 1'000'000'000;
    std::int64_t nsec = modified_ns % 1'000'000'000;
    if (nsec < 0) { nsec += 1'000'000'000; --sec; }
    struct ::timespec times[2]{};
    times[0].tv_nsec = UTIME_OMIT;
    times[1].tv_sec = static_cast<time_t>(sec);
    times[1].tv_nsec = static_cast<long>(nsec);
    return ::utimensat(AT_FDCWD, std::string(path).c_str(), times, 0) == 0;
}

FileLock::~FileLock() { release(); }

#if defined(__EMSCRIPTEN__)
namespace {
// Emscripten's flock excludes nothing: the module's own table of held files excludes its other holders, as flock does on another open
std::mutex g_held_mutex;
struct HeldFile { dev_t device; ino_t inode; bool shared; };
std::vector<HeldFile> g_held;
bool hold_file(const struct stat& st, bool shared) {
    const std::lock_guard lock(g_held_mutex);
    for (const HeldFile& f : g_held)
        if (f.device == st.st_dev && f.inode == st.st_ino && !(shared && f.shared)) return false;
    g_held.push_back({st.st_dev, st.st_ino, shared});
    return true;
}
void drop_file(int fd) noexcept {
    struct stat st {};
    if (::fstat(fd, &st) != 0) return;
    const std::lock_guard lock(g_held_mutex);
    const auto it = std::find_if(g_held.begin(), g_held.end(), [&](const HeldFile& f) { return f.device == st.st_dev && f.inode == st.st_ino; });
    if (it != g_held.end()) g_held.erase(it);
}
}  // namespace
#endif

bool FileLock::acquire(std::string_view path, bool* busy_out) { return acquire_impl(path, busy_out, false); }
bool FileLock::acquire_shared(std::string_view path, bool* busy_out) { return acquire_impl(path, busy_out, true); }

bool FileLock::acquire_impl(std::string_view path, bool* busy_out, bool shared) {
    if (detail::refused_path(path, shared ? detail::FileUse::Read : detail::FileUse::Write)) return false;
    release();
    if (busy_out != nullptr) *busy_out = false;
    if (const detail::MountHit m = detail::mounted(path)) return !shared && detail::refuse_write(m, path, "lock");
    const std::string p(path);
    for (int attempt = 0; attempt < 16; ++attempt) {
        // a link at the lock's path is refused, never followed: the note would overwrite what it names
        const int fd = detail::open_file(p.c_str(), (shared ? O_RDONLY : O_RDWR | O_CREAT) | O_CLOEXEC | O_NOFOLLOW, 0644);
        if (fd < 0) return false;
        int locked = 0;
        do locked = ::flock(fd, (shared ? LOCK_SH : LOCK_EX) | LOCK_NB); while (locked != 0 && errno == EINTR);
        if (locked != 0) {
            if (busy_out != nullptr) *busy_out = errno == EWOULDBLOCK;
            ::close(fd);
            return false;
        }
        struct stat fd_st {}, path_st {};
        if (::fstat(fd, &fd_st) == 0 && ::lstat(p.c_str(), &path_st) == 0 &&
            fd_st.st_dev == path_st.st_dev && fd_st.st_ino == path_st.st_ino) {
#if defined(__EMSCRIPTEN__)
            if (!hold_file(fd_st, shared)) {
                if (busy_out != nullptr) *busy_out = true;
                ::close(fd);
                return false;
            }
#endif
            handle_ = fd;
            return true;
        }
        (void)::flock(fd, LOCK_UN);
        ::close(fd);
    }
    return false;
}

bool FileLock::write_note(std::string_view text) {
    if (handle_ == -1) return false;
    const int fd = static_cast<int>(handle_);
    // written before it is cut: a power cut in between leaves the old text or the new one, never none
    return ::lseek(fd, 0, SEEK_SET) == 0 && write_all(fd, reinterpret_cast<const std::uint8_t*>(text.data()), text.size()) && ::ftruncate(fd, static_cast<off_t>(text.size())) == 0;
}

bool FileLock::read_note(std::string_view path, std::string& out) { return read_text(path, out); }

bool FileLock::set_inheritable(bool on) noexcept { return handle_ != -1 && ::fcntl(static_cast<int>(handle_), F_SETFD, on ? 0 : FD_CLOEXEC) == 0; }

void FileLock::release() noexcept {
    if (handle_ == -1) return;
#if defined(__EMSCRIPTEN__)
    drop_file(static_cast<int>(handle_));
#endif
    (void)::flock(static_cast<int>(handle_), LOCK_UN);
    ::close(static_cast<int>(handle_));
    handle_ = -1;
}

AppendFile::~AppendFile() { close(); }

bool AppendFile::open(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    close();
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "append to");
    const int fd = detail::open_file(std::string(path).c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return false;
    handle_ = fd;
    path_ = std::string(path);
    return true;
}

bool AppendFile::create_new(std::string_view path, bool* exists_out) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    close();
    if (exists_out != nullptr) *exists_out = false;
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "create");
    const int fd = detail::open_file(std::string(path).c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) {
        if (exists_out != nullptr) *exists_out = errno == EEXIST || errno == ELOOP;
        return false;
    }
    handle_ = fd;
    path_ = std::string(path);
    return true;
}

namespace {
// `fd` kept when it is a regular file, its first `head_bytes` bytes in `head`; closed otherwise.
bool adopt_existing(int fd, std::string& head, std::size_t head_bytes) {
    struct ::stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { ::close(fd); return false; }
    head.resize(head_bytes);
    std::size_t done = 0;
    while (done < head_bytes) {
        const ssize_t n = ::pread(fd, head.data() + done, head_bytes - done, static_cast<off_t>(done));
        if (n < 0) { if (errno == EINTR) continue; ::close(fd); head.clear(); return false; }
        if (n == 0) break;
        done += static_cast<std::size_t>(n);
    }
    head.resize(done);
    return true;
}
}  // namespace

bool AppendFile::open_existing(std::string_view path, std::string& head, std::size_t head_bytes) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    close();
    head.clear();
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "append to");
    const int fd = detail::open_file(std::string(path).c_str(), O_RDWR | O_APPEND | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 || !adopt_existing(fd, head, head_bytes)) return false;
    handle_ = fd;
    path_ = std::string(path);
    return true;
}

bool AppendFile::create_new_below(std::string_view root, std::string_view relative, std::string& error, bool* exists_out) {
    if (detail::refused_path(join(root, relative), detail::FileUse::Write)) { error = detail::outside_text(join(root, relative)); return false; }
    close();
    error.clear();
    if (exists_out != nullptr) *exists_out = false;
    detail::write_below_pause();
    const std::string full = join(root, relative);
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "create");
    std::string leaf;
    const int dir = open_parent_below(std::string(root), relative, false, leaf, error);
    if (dir < 0) return false;
    const int fd = detail::open_file_at(dir, leaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_APPEND | O_CLOEXEC, 0644);
    const int err = errno;
    ::close(dir);
    if (fd < 0) {
        if (exists_out != nullptr) *exists_out = err == EEXIST || err == ELOOP;
        return false;
    }
    handle_ = fd;
    path_ = full;
    return true;
}

bool AppendFile::open_existing_below(std::string_view root, std::string_view relative, std::string& head, std::size_t head_bytes, std::string& error) {
    if (detail::refused_path(join(root, relative), detail::FileUse::Write)) { error = detail::outside_text(join(root, relative)); return false; }
    close();
    error.clear();
    head.clear();
    detail::write_below_pause();
    const std::string full = join(root, relative);
    if (detail::refused_path(full, detail::FileUse::Write)) { error = detail::outside_text(full); return false; }
    if (const detail::MountHit m = detail::mounted(full)) return detail::refuse_write(m, full, "append to");
    std::string leaf;
    const int dir = open_parent_below(std::string(root), relative, false, leaf, error);
    if (dir < 0) return false;
    const int fd = detail::open_file_at(dir, leaf.c_str(), O_RDWR | O_APPEND | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    ::close(dir);
    if (fd < 0 || !adopt_existing(fd, head, head_bytes)) return false;
    handle_ = fd;
    path_ = full;
    return true;
}

bool AppendFile::last_byte(char& out) {
    if (handle_ == -1) return false;
    const int fd = static_cast<int>(handle_);
    struct ::stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size <= 0) return false;
    for (;;) {
        const ssize_t n = ::pread(fd, &out, 1, static_cast<off_t>(st.st_size - 1));
        if (n < 0 && errno == EINTR) continue;
        return n == 1;
    }
}

bool AppendFile::write(std::string_view bytes) {
    JAGE_PROFILE_ZONE("file.append", "platform");
    if (handle_ == -1) return false;
    const int fd = static_cast<int>(handle_);
    for (;;) {
        const ssize_t n = ::write(fd, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return false;
        if (static_cast<std::size_t>(n) == bytes.size()) return true;
        // a short write: the rest follows; readers drop a line without its newline
        return write_all(fd, reinterpret_cast<const std::uint8_t*>(bytes.data()) + n, bytes.size() - static_cast<std::size_t>(n));
    }
}

bool AppendFile::sync() {
    JAGE_PROFILE_ZONE("file.sync", "platform");
    return handle_ != -1 && detail::flush_file(static_cast<int>(handle_));
}

void AppendFile::close() noexcept {
    if (handle_ != -1) ::close(static_cast<int>(handle_));
    handle_ = -1;
}

OutputFile::~OutputFile() { close(); }

bool OutputFile::open(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Write)) return false;
    close();
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "write");
    if (detail::newer_engine_wrote(path)) return false;
    const int fd = detail::open_file(std::string(path).c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) return false;
    handle_ = fd;
    offset_ = 0;
    return true;
}

bool OutputFile::write(std::string_view bytes) {
    errno = 0;
    if (!write_at(offset_, bytes)) {
        // a pipe or a terminal has no offsets and takes nothing above: its bytes go in order
        if (handle_ == -1 || (errno != ESPIPE && errno != ENXIO)) return false;
        if (!write_all(static_cast<int>(handle_), reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size())) return false;
    }
    offset_ += bytes.size();
    return true;
}

bool OutputFile::write_at(std::uint64_t offset, std::string_view bytes) {
    JAGE_PROFILE_ZONE("file.write", "platform");
    if (handle_ == -1) return false;
    std::size_t done = 0;
    while (done < bytes.size()) {
        const ssize_t n = ::pwrite(static_cast<int>(handle_), bytes.data() + done, bytes.size() - done, static_cast<off_t>(offset + done));
        if (n < 0) { if (errno == EINTR) continue; return false; }
        if (n == 0) return false;
        done += static_cast<std::size_t>(n);
    }
    return true;
}

void OutputFile::close() noexcept {
    if (handle_ != -1) ::close(static_cast<int>(handle_));
    handle_ = -1;
}

bool ProtocolOutput::take() {
    if (kept_ != -1) return false;
    std::fflush(stdout);
    const int kept = ::fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
    if (kept < 0) return false;
    if (::dup2(STDERR_FILENO, STDOUT_FILENO) < 0) {  // started without a standard error
        const int nowhere = detail::open_file("/dev/null", O_WRONLY | O_CLOEXEC);
        const bool redirected = nowhere >= 0 && ::dup2(nowhere, STDOUT_FILENO) >= 0;
        if (nowhere > STDERR_FILENO) ::close(nowhere);
        if (!redirected) { ::close(kept); return false; }
    }
    kept_ = kept;
    return true;
}

ProtocolOutput::~ProtocolOutput() {
    if (kept_ == -1) return;
    std::fflush(stdout);
    (void)::dup2(kept_, STDOUT_FILENO);
    ::close(kept_);
}

bool ProtocolOutput::write(std::string_view bytes) {
    if (kept_ == -1) return std::fwrite(bytes.data(), 1, bytes.size(), stdout) == bytes.size() && std::fflush(stdout) == 0;
    while (!bytes.empty()) {
        const ssize_t n = ::write(kept_, bytes.data(), bytes.size());
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        bytes.remove_prefix(static_cast<std::size_t>(n));
    }
    return true;
}

StdoutCapture::~StdoutCapture() {
    std::string ignored;
    if (file_ != -1) (void)end(ignored);
}

bool StdoutCapture::begin(std::string_view file) {
    if (detail::refused_path(file, detail::FileUse::Write)) return false;
    if (file_ != -1) return false;
    if (detail::mounted(file)) return false;
    const int fd = detail::open_file(std::string(file).c_str(), O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
    if (fd < 0) return false;
    std::fflush(stdout);
    const int saved = ::dup(::fileno(stdout));
    if (saved < 0 || ::dup2(fd, ::fileno(stdout)) < 0) {
        if (saved >= 0) ::close(saved);
        ::close(fd);
        (void)remove_file(file);
        return false;
    }
    file_ = fd;
    saved_ = saved;
    path_ = std::string(file);
    return true;
}

bool StdoutCapture::end(std::string& out) {
    if (file_ == -1) return false;
    std::fflush(stdout);
    (void)::dup2(saved_, ::fileno(stdout));
    ::close(saved_);
    ::close(file_);
    file_ = -1;
    saved_ = -1;
    std::vector<std::uint8_t> bytes;
    const bool ok = read_system_file(path_, ~std::uint64_t{0}, bytes);
    out.assign(bytes.begin(), bytes.end());
    (void)remove_file(path_);
    path_.clear();
    return ok;
}

MappedFile::~MappedFile() { close(); }
MappedFile::MappedFile(MappedFile&& o) noexcept : data_(o.data_), size_(o.size_), handle_(o.handle_), keep_(std::move(o.keep_)), tree_(std::move(o.tree_)) { o.data_ = nullptr; o.size_ = 0; o.handle_ = nullptr; }
MappedFile& MappedFile::operator=(MappedFile&& o) noexcept {
    if (this != &o) { close(); data_ = o.data_; size_ = o.size_; handle_ = o.handle_; keep_ = std::move(o.keep_); tree_ = std::move(o.tree_); o.data_ = nullptr; o.size_ = 0; o.handle_ = nullptr; }
    return *this;
}

bool MappedFile::open(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    close();
    if (const detail::MountHit m = detail::mounted(path)) return detail::mount_map(m, data_, size_, keep_, tree_);
    return open_file(path);
}

bool MappedFile::open_beneath(std::string_view path, std::string_view root) {
    if (detail::refused_path(path, detail::FileUse::Read)) return false;
    close();
    if (const detail::MountHit m = detail::mounted_beneath(path, root)) return detail::mount_map(m, data_, size_, keep_, tree_);
    return open_file(path);
}

bool MappedFile::open_file(std::string_view path) {
    JAGE_PROFILE_ZONE("file.map", "platform");
    const int fd = detail::open_file(std::string(path).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    struct ::stat st{};
    if (::fstat(fd, &st) != 0 || S_ISDIR(st.st_mode)) { ::close(fd); return false; }
    size_ = static_cast<std::size_t>(st.st_size);
    if (size_ == 0) { ::close(fd); data_ = reinterpret_cast<const std::uint8_t*>(""); return true; }
    void* p = ::mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (p == MAP_FAILED) { size_ = 0; return false; }
    data_ = static_cast<const std::uint8_t*>(p);
    return true;
}

void MappedFile::unload(std::size_t offset, std::size_t size) const noexcept {
    if (data_ == nullptr || offset >= size_) return;
    const std::span<const std::uint8_t> part(data_ + offset, std::min(size, size_ - offset));
    if (tree_ != nullptr) tree_->unload(part);
    else if (keep_ == nullptr) detail::unload_pages(part);
}

void MappedFile::read_ahead(std::size_t offset, std::size_t size) const noexcept {
    if (data_ == nullptr || offset >= size_) return;
    const std::span<const std::uint8_t> part(data_ + offset, std::min(size, size_ - offset));
    if (tree_ != nullptr) tree_->read_ahead(part);
    else if (keep_ == nullptr) detail::read_ahead_pages(part);
}

namespace detail {
bool read_head(std::string_view path, std::size_t bytes, std::string& out) {
    out.clear();
    if (mounted(path)) return false;
    const int fd = detail::open_file(std::string(path).c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    struct ::stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) { ::close(fd); return false; }
    out.resize(bytes);
    ssize_t n = 0;
    do n = ::read(fd, out.data(), bytes); while (n < 0 && errno == EINTR);
    ::close(fd);
    out.resize(n > 0 ? static_cast<std::size_t>(n) : 0);
    return n >= 0;
}
namespace {
void advise_pages(std::span<const std::uint8_t> bytes, int advice) noexcept {
    if (bytes.empty()) return;
    const auto page = static_cast<std::uintptr_t>(::sysconf(_SC_PAGESIZE));
    const std::uintptr_t from = reinterpret_cast<std::uintptr_t>(bytes.data()) & ~(page - 1);
    const std::uintptr_t to = (reinterpret_cast<std::uintptr_t>(bytes.data()) + bytes.size() + page - 1) & ~(page - 1);
    (void)::madvise(reinterpret_cast<void*>(from), to - from, advice);
}
}  // namespace
void unload_pages(std::span<const std::uint8_t> bytes) noexcept { advise_pages(bytes, MADV_DONTNEED); }
void read_ahead_pages(std::span<const std::uint8_t> bytes) noexcept {
#if defined(__linux__)
    constexpr std::size_t kStep = 128 * 1024;  // the kernel cuts one hint to the device's read-ahead window and drops the rest
    for (; bytes.size() > kStep; bytes = bytes.subspan(kStep)) advise_pages(bytes.first(kStep), MADV_WILLNEED);
#endif
    advise_pages(bytes, MADV_WILLNEED);
}
}  // namespace detail

void MappedFile::close() noexcept {
    tree_.reset();
    if (keep_ != nullptr) keep_.reset();
    else if (data_ != nullptr && size_ != 0) ::munmap(const_cast<std::uint8_t*>(data_), size_);
    data_ = nullptr;
    size_ = 0;
}

namespace {
std::string final_executable_path() {
#if defined(__APPLE__)
    char buf[4096];
    std::uint32_t n = sizeof buf;
    if (_NSGetExecutablePath(buf, &n) != 0) return {};
    std::string real = realpath_settled(buf);
    return real.empty() ? std::string(buf) : real;
#else
    char buf[4096];
    const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
    if (n < 0) return {};
    buf[n] = '\0';
    return std::string(buf);
#endif
}
std::string& held_executable_path() {
    static std::string held = final_executable_path();
    return held;
}
// taken before main, so pointing a link on the way elsewhere changes nothing for this process
[[maybe_unused]] const bool kExecutablePathHeld = !held_executable_path().empty();
}  // namespace

std::string executable_path() { return held_executable_path(); }

std::string executable_directory() { return std::string(parent_path(executable_path())); }

void set_executable_path(std::string_view path) { held_executable_path() = std::string(path); }

std::string current_directory() {
    char buf[4096];
    return ::getcwd(buf, sizeof buf) != nullptr ? std::string(buf) : std::string();
}

bool set_current_directory(std::string_view path) {
    if (detail::refused_path(path, detail::FileUse::Look)) return false;
    return ::chdir(std::string(path).c_str()) == 0;
}

std::string temp_directory() {
    const char* t = std::getenv("TMPDIR");
#if defined(__ANDROID__)
    std::string p = (t != nullptr && *t != '\0') ? t : !android::cache_directory().empty() ? android::cache_directory() : "/data/local/tmp";
#else
    std::string p = (t != nullptr && *t != '\0') ? t : "/tmp";
#endif
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    return p;
}

#if !defined(__ANDROID__)
namespace {
std::string home() {
    const char* h = std::getenv("HOME");
    return (h != nullptr && *h != '\0') ? h : "/tmp";
}
}  // namespace
#endif

std::string user_home_directory() {
#if defined(__ANDROID__)
    return {};
#else
    const char* h = std::getenv("HOME");
    return h != nullptr && h[0] == '/' ? normalize(h) : std::string();
#endif
}

std::string user_pictures_directory() {
    const std::string h = user_home_directory();
    if (h.empty()) return {};
#if !defined(__APPLE__)
    // user-dirs.dirs: XDG_PICTURES_DIR="$HOME/Bilder"
    const char* config = std::getenv("XDG_CONFIG_HOME");
    std::string text;
    constexpr std::string_view kKey = "\nXDG_PICTURES_DIR=\"";
    if (read_text(join(config != nullptr && config[0] == '/' ? std::string(config) : join(h, ".config"), "user-dirs.dirs"), text)) {
        text.insert(text.begin(), '\n');
        if (const std::size_t at = text.find(kKey); at != std::string::npos) {
            const std::size_t from = at + kKey.size(), to = text.find('"', from);
            const std::string value = to == std::string::npos ? std::string() : text.substr(from, to - from);
            if (value.starts_with("$HOME/")) return normalize(join(h, value.substr(6)));
            if (value.starts_with("/")) return normalize(value);
        }
    }
#endif
    return join(h, "Pictures");
}

std::string user_data_root_override() {
    const char* ov = std::getenv("JAGE_USER_DATA_DIR");
    if (ov == nullptr || ov[0] == '\0') return {};
    if (ov[0] == '/') return normalize(ov);
    warn_relative_user_data_root(ov);
    return {};
}

std::string user_data_directory(std::string_view app) {
    std::string root = user_data_root_override();
#if defined(__EMSCRIPTEN__)
    if (root.empty()) root = web::persistent_root();
#endif
#if defined(__ANDROID__)
    return join(!root.empty() ? root : android::files_directory().empty() ? temp_directory() : android::files_directory(), app);
#elif defined(__APPLE__)
    return join(!root.empty() ? root : join(home(), "Library/Application Support"), app);
#else
    const char* x = std::getenv("XDG_DATA_HOME");
    return join(!root.empty() ? root : (x != nullptr && *x != '\0') ? std::string(x) : join(home(), ".local/share"), app);
#endif
}

std::string user_local_data_directory(std::string_view app) { return user_data_directory(app); }

std::string user_cache_directory(std::string_view app) {
    if (const char* ov = std::getenv("JAGE_USER_CACHE_DIR"); ov != nullptr && ov[0] == '/') {
        const std::string p = join(normalize(ov), app);
        make_user_folder(p, app);
        return p;
    }
#if defined(__ANDROID__)
    const std::string p = join(android::cache_directory().empty() ? temp_directory() : android::cache_directory(), app);
#elif defined(__APPLE__)
    const std::string p = join(join(home(), "Library/Caches"), app);
#else
    const char* x = std::getenv("XDG_CACHE_HOME");
    const std::string p = join((x != nullptr && *x != '\0') ? x : join(home(), ".cache"), app);
#endif
    make_user_folder(p, app);
    return p;
}

}  // namespace jage::platform
