#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/lifetime.hpp"

namespace jage::platform {

// Paths are UTF-8 with forward slashes on every platform; nothing throws, failure is the return value.
struct FileInfo {
    std::string name;      // entry name, not the full path
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0;  // nanoseconds since the Unix epoch
    bool directory = false;
    bool link = false;  // list_directory: the entry itself is a symbolic link or junction
    // The change time, which setting the modification time does not set back; 0 where the answer has none (a mount, FAT and a plain stat on Windows).
    std::int64_t changed_ns = 0;
};
// A newer engine wrote the file at `path` (core/file_format.hpp), as `why` says: no function here writes over or replaces it, and each says so with an error.
[[nodiscard]] bool newer_engine_file(std::string_view path, std::string& why);

[[nodiscard]] bool read_file(std::string_view path, std::vector<std::uint8_t>& out);
// Check the size before allocating for a file, or before appending each block of a POSIX pipe.
[[nodiscard]] bool read_file_bounded(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out);
[[nodiscard]] bool read_text(std::string_view path, std::string& out);
// Why the read_file or read_text of `path` that just failed on this thread did: the system's words, asked before any other call.
[[nodiscard]] std::string read_failure(std::string_view path);
// The same for the write_file, write_text or create_directories of `path` that just failed, and for a write through a file open at it.
[[nodiscard]] std::string write_failure(std::string_view path);
// Head: the first `max_bytes` of a regular file of any size and any number of names
enum class BelowRead : std::uint8_t { Whole, Head };
// `relative` ("a/b/c") below `root` read through handles that follow no link below `root`: each folder no link, the file a regular one of one name
// and at most `max_bytes`, all checked on the handle it is read from (Windows: the folders held without delete sharing meanwhile).
[[nodiscard]] bool read_file_below(std::string_view root, std::string_view relative, std::uint64_t max_bytes, std::vector<std::uint8_t>& out, BelowRead mode = BelowRead::Whole);
// The file on disk, read past any mount at it: the base a mounted tree is laid over.
[[nodiscard]] bool read_disk_file(std::string_view path, std::vector<std::uint8_t>& out);
// UTF-8 text as editors write it: a leading byte order mark dropped, UTF-16 and UTF-32 (by their mark) refused with the reason.
[[nodiscard]] bool utf8_text(std::string& text, std::string& error);
[[nodiscard]] std::string_view without_utf8_bom(std::string_view text JAGE_LIFETIMEBOUND) noexcept;
[[nodiscard]] bool read_utf8_text(std::string_view path, std::string& out, std::string& error);  // read_text, then utf8_text
[[nodiscard]] bool write_file(std::string_view path, std::span<const std::uint8_t> data);  // atomic: temp file plus rename
// write_file for a caller that says itself why: a full disk is told in `full`, ": its disk is full, 0.3 MB free", in place of the Error.
[[nodiscard]] bool write_file(std::string_view path, std::span<const std::uint8_t> data, std::string& full);
[[nodiscard]] bool write_text(std::string_view path, std::string_view text);
// write_file of `relative` ("a/b/c", folded) below `root` (a resolved spelling) through folder handles: a folder that turned into a link out since the check is refused.
[[nodiscard]] bool write_file_below(std::string_view root, std::string_view relative, std::span<const std::uint8_t> data, std::string& error, bool make_folders = false);
[[nodiscard]] bool exists(std::string_view path);
[[nodiscard]] bool is_directory(std::string_view path);
// The path itself, never what a link names, is a regular file on disk: false for a link, a folder, a pipe, a device and a mounted archive's entry.
[[nodiscard]] bool is_regular_file(std::string_view path);
[[nodiscard]] bool stat(std::string_view path, FileInfo& out);
// stat with the change time on Windows too, where it costs one open.
[[nodiscard]] bool stat_with_change_time(std::string_view path, FileInfo& out);
[[nodiscard]] bool stat_beneath(std::string_view path, std::string_view root, FileInfo& out);
// A regular file as it is at this moment: size, modification and change time (POSIX st_ctime, Windows ChangeTime) and identity on its volume
// (POSIX st_dev and st_ino, Windows the volume serial and file index). A link at the name (Windows: a name surrogate) is no file: false.
struct FileIdentity {
    std::uint64_t size = 0;
    std::int64_t modified_ns = 0, changed_ns = 0;
    std::uint64_t volume = 0, file = 0;
    bool operator==(const FileIdentity&) const = default;
};
[[nodiscard]] bool file_identity(std::string_view path, FileIdentity& out);
// Whether what was read of a file at the wall time `seen_ns` holds while it is still `id`: a write since has moved the change time. Not on
// FAT and exFAT, whose change time is the modification time in whole milliseconds, nor on a share, which may answer old times for seconds.
[[nodiscard]] constexpr bool read_holds(const FileIdentity& id, std::int64_t seen_ns) noexcept { return id.changed_ns % 1'000'000 != 0 && id.changed_ns + 20'000'000 <= seen_ns; }
// The file read through one handle opened without following a link: `id` from that handle before the read, false when the handle's identity
// differs after it, the file is larger than `max_bytes` or no regular file. What a cache of verified files hashes.
[[nodiscard]] bool read_file_identity(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out, FileIdentity& id);
// Updates the file's filesystem modification time to now without changing its contents; returns false on a read-only mount.
[[nodiscard]] bool touch_modified_time(std::string_view path);
// Sets the file's modification time to `modified_ns` (nanoseconds since the Unix epoch, as FileInfo); false on a read-only mount.
[[nodiscard]] bool set_modified_time(std::string_view path, std::int64_t modified_ns);
[[nodiscard]] bool create_directories(std::string_view path);
// Opens a folder whose owner, this user, may read and write it and not enter it, as a narrowed mask leaves one. False for every other lock and a link.
#if defined(__APPLE__) || defined(__linux__) || defined(__EMSCRIPTEN__)
[[nodiscard]] bool reopen_own_folder(std::string_view path);
#else
[[nodiscard]] inline bool reopen_own_folder(std::string_view) { return false; }
#endif
[[nodiscard]] bool remove_file(std::string_view path);
[[nodiscard]] bool remove_directory(std::string_view path);  // recursive, read-only files included; a link at any level is removed, never followed
[[nodiscard]] bool remove_empty_directory(std::string_view path);  // non-recursive: removes an empty directory only; false for non-empty, link, or read-only mount
[[nodiscard]] bool rename(std::string_view from, std::string_view to, std::string* error = nullptr);
// rename that never replaces: false with `exists_out` when anything is at `to`.
[[nodiscard]] bool rename_new(std::string_view from, std::string_view to, bool* exists_out = nullptr, std::string* error = nullptr);
// A copy of a file under a name that must be free, its permission bits included: a clone that shares the blocks where the volume makes
// one (APFS, Btrfs, XFS, a ReFS the system's copy clones on), else the bytes. Synced.
[[nodiscard]] bool copy_file(std::string_view from, std::string_view to, bool* cloned = nullptr);
[[nodiscard]] bool clones_files(std::string_view folder);  // a copy within this folder's volume surely takes no space
[[nodiscard]] bool on_local_volume(std::string_view path);   // false on a network share, and when the system does not say
// The drive the folder lies on, by a name that is the same after it was taken off and came back; empty when the system does not say. False: no folder is there.
[[nodiscard]] bool volume_of(std::string_view folder, std::string& id);
// The file's content, and whatever was synced before it, on the medium itself: what a power cut leaves.
[[nodiscard]] bool sync_file(std::string_view path);
// Whether this process may change what is at `path`: a file that is not read-only, a folder it may put files into.
[[nodiscard]] bool writable(std::string_view path);
// The permission bits of a file, which write_file does not carry over; 0 on Windows, where set_file_mode does nothing.
[[nodiscard]] std::uint32_t file_mode(std::string_view path);
[[nodiscard]] bool set_file_mode(std::string_view path, std::uint32_t mode);
// Shared files are rewritten whole: write `temp_sibling(target)`, then `replace_file` renames it over the target.
[[nodiscard]] std::string temp_sibling(std::string_view path);  // "<path>.tmp-<pid>-<n>", unique per process and call
[[nodiscard]] bool replace_file(std::string_view from, std::string_view to);  // `from` is removed on failure
// As replace_file for a file write_file, copy_file or sync_file has flushed: no second flush, and its permission bits stay.
[[nodiscard]] bool replace_flushed_file(std::string_view from, std::string_view to);
// The entries sorted by name; false for a folder that cannot be read to its end or holds a name that could not be looked at, and `out` then has what was read of it.
// A link whose target may not be looked at is left out with a warning and changes nothing in the answer; `unseen` takes its name (POSIX).
[[nodiscard]] bool list_directory(std::string_view path, std::vector<FileInfo>& out, std::vector<std::string>* unseen = nullptr);
[[nodiscard]] bool list_directory_beneath(std::string_view path, std::string_view root, std::vector<FileInfo>& out, std::vector<std::string>* unseen = nullptr);
// As list_directory for a folder that need not be there: a missing one holds nothing. After false nothing is deleted, moved or taken for empty: names are missing.
[[nodiscard]] bool list_if_there(std::string_view path, std::vector<FileInfo>& out);
// As list_directory, and a link whose target is missing is listed too, with `link` set: every name the folder holds.
[[nodiscard]] bool list_directory_all(std::string_view path, std::vector<FileInfo>& out);
// Of several processes or hosts creating one name, exactly one succeeds; `exists_out`: it existed.
[[nodiscard]] bool create_exclusive(std::string_view path, std::span<const std::uint8_t> data, bool* exists_out = nullptr, bool sync = true);
// A new file readable and writable by its owner only from its creation, synced; false when anything is at `path`, a dangling link included,
// and on Apple when the folder hands the new file an access list entry.
[[nodiscard]] bool create_private(std::string_view path, std::span<const std::uint8_t> data);
// The directory and its parents, the directory itself its owner's only (POSIX 0700, Windows owned by the user with an access list of the user alone),
// narrowed when it was wider; false for a link at the name, on Apple for an access list entry, on Windows for an owner the process may not own with.
[[nodiscard]] bool create_private_directories(std::string_view path);
// As above, but the last component must be new.
[[nodiscard]] bool create_new_private_directory(std::string_view path);

// Makes a rename into the directory durable (POSIX fsync of the directory, true where the volume flushes none; Windows commits it with the rename).
[[nodiscard]] bool sync_directory(std::string_view path);

// A lock on a file between processes (`flock`; on Windows an open that allows no other writer), held until released or destroyed; the system drops it with its holder, however that ends.
class FileLock {
public:
    FileLock() = default;
    ~FileLock();
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    [[nodiscard]] bool acquire(std::string_view path, bool* busy_out = nullptr);  // false at once when another process holds it (`busy_out`) or a link is at `path`, never followed
    [[nodiscard]] bool acquire_shared(std::string_view path, bool* busy_out = nullptr);  // existing file, read only, compatible with other readers
    // The holder's note is the text of the lock file: written by the holder after `acquire`, read by any process, empty until written.
    [[nodiscard]] bool write_note(std::string_view text);
    [[nodiscard]] static bool read_note(std::string_view path, std::string& out);
    // While on, a child process started keeps the lock open (the default closes it on exec): the lock then lasts as long as any process that has it.
    [[nodiscard]] bool set_inheritable(bool on) noexcept;
    void release() noexcept;
    [[nodiscard]] bool held() const noexcept { return handle_ != -1; }
private:
    [[nodiscard]] bool acquire_impl(std::string_view path, bool* busy_out, bool shared);
    std::intptr_t handle_ = -1;  // fd or HANDLE
};

// A folder held open by its handle, opened once with its last name never followed (on Windows no name-surrogate reparse point),
// for writes and removals below it; same() tells whether a path leads to it now, so what a caller read by the path is bound to the folder held.
class HeldFolder {
public:
    HeldFolder() = default;
    ~HeldFolder();
    HeldFolder(const HeldFolder&) = delete;
    HeldFolder& operator=(const HeldFolder&) = delete;
    [[nodiscard]] bool open(std::string_view path, std::string& error);
    // The file or link `relative` ("a/b/c") below the folder removed as itself, or with `folder` the empty folder there: no folder on
    // the way is followed through a link, so one that turned into a link since the caller looked is refused.
    [[nodiscard]] bool remove_below(std::string_view relative, std::string& error, bool folder = false) const;
    [[nodiscard]] bool same(std::string_view path) const;  // `path`, through its links, is the folder held
    // `relative` written as write_file writes it, through folder handles from the held one, missing folders made; `executable` mode 0755.
    [[nodiscard]] bool write_below(std::string_view relative, std::span<const std::uint8_t> data, std::string& error, bool executable = false) const;
    // `relative` made exclusively the same way; `there` tells that something was at its name.
    [[nodiscard]] bool create_below(std::string_view relative, std::span<const std::uint8_t> data, bool& there, std::string& error) const;
    // The file `from` copied to `relative` as copy_file copies (a clone where the volume makes one, its mode bits), the name made exclusively.
    [[nodiscard]] bool copy_below(std::string_view from, std::string_view relative, bool& there, bool* cloned, std::string& error) const;
    [[nodiscard]] bool make_below(std::string_view relative, std::string& error) const;  // the folder with the folders on the way
    [[nodiscard]] bool mark_executable_below(std::string_view relative, std::string& error) const;  // mode 0755, the file opened without a link
    // The file, link or tree at `relative` removed, each link as itself and never followed; true when nothing is there.
    [[nodiscard]] bool remove_tree_below(std::string_view relative, std::string& error) const;
    void close() noexcept;
    [[nodiscard]] bool held() const noexcept { return handle_ != -1; }
    [[nodiscard]] const std::string& folder_path() const noexcept { return path_; }  // as resolved when opened
private:
    std::string path_;
    std::intptr_t handle_ = -1;  // fd or HANDLE
};

// While it lives, the writes and removals of write_file, write_text, create_exclusive, copy_file, create_directories, set_executable, remove_file,
// remove_link, remove_directory and remove_empty_directory at or below the held folder, by its path or `spelling`, go through its handle.
class WritesThrough {
public:
    WritesThrough(const HeldFolder& folder, std::string_view spelling);
    ~WritesThrough();
    WritesThrough(const WritesThrough&) = delete;
    WritesThrough& operator=(const WritesThrough&) = delete;
private:
    const HeldFolder* folder_;
};

// One system call per write: lines appended whole stay whole when the process is killed.
class AppendFile {
public:
    AppendFile() = default;
    ~AppendFile();
    AppendFile(const AppendFile&) = delete;
    AppendFile& operator=(const AppendFile&) = delete;
    [[nodiscard]] bool open(std::string_view path);
    // A new file only, never through a link (O_EXCL | O_NOFOLLOW, CREATE_NEW) nor a Windows stream ("a.txt:s"); `exists_out`: something was at the name, a device included.
    [[nodiscard]] bool create_new(std::string_view path, bool* exists_out = nullptr);
    // An existing regular file only, a link at its name refused; `head` gets its first `head_bytes` bytes at most.
    [[nodiscard]] bool open_existing(std::string_view path, std::string& head, std::size_t head_bytes);
    // The same for `relative` ("a/b/c", folded) below `root` (a resolved spelling), opened through folder handles as write_file_below walks:
    // `error` is empty when the file at the name is what refuses (there, a link, no regular file), else it says why.
    [[nodiscard]] bool create_new_below(std::string_view root, std::string_view relative, std::string& error, bool* exists_out = nullptr);
    [[nodiscard]] bool open_existing_below(std::string_view root, std::string_view relative, std::string& head, std::size_t head_bytes, std::string& error);
    // The file's last byte through a handle of open_existing; false for an empty file or another handle.
    [[nodiscard]] bool last_byte(char& out);
    [[nodiscard]] bool write(std::string_view bytes);
    [[nodiscard]] bool sync();
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept { return handle_ != -1; }
    [[nodiscard]] std::intptr_t native() const noexcept { return handle_; }  // for a write a signal handler makes itself
private:
    std::intptr_t handle_ = -1;  // fd or HANDLE
    std::string path_;           // Windows: sync flushes through a second handle
};

// A file written in place from its start, made or emptied by `open`, the bytes as given (LF stays LF on Windows); refused below a mount.
// `write_at` rewrites bytes already written (a header counting what followed); a write the system takes no byte of fails.
class OutputFile {
public:
    OutputFile() = default;
    ~OutputFile();
    OutputFile(const OutputFile&) = delete;
    OutputFile& operator=(const OutputFile&) = delete;
    [[nodiscard]] bool open(std::string_view path);
    [[nodiscard]] bool write(std::string_view bytes);  // after what was written, one system call when the system takes it whole
    [[nodiscard]] bool write_at(std::uint64_t offset, std::string_view bytes);  // leaves where `write` goes next as it was
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept { return handle_ != -1; }
private:
    std::intptr_t handle_ = -1;  // fd or HANDLE
    std::uint64_t offset_ = 0;
};

// Standard output for one writer alone: from `take` on, `write` reaches it, and what else this process or a child of it prints there goes to standard
// error (manual 04, "A protocol on standard output"); the end of the object puts it back.
class ProtocolOutput {
public:
    ProtocolOutput() = default;
    ~ProtocolOutput();
    ProtocolOutput(const ProtocolOutput&) = delete;
    ProtocolOutput& operator=(const ProtocolOutput&) = delete;
    [[nodiscard]] bool take();                          // false: standard output is as it was
    [[nodiscard]] bool write(std::string_view bytes);  // without `take`, or when it failed, to standard output as it is
private:
    int kept_ = -1;  // the descriptor of the standard output that was taken
};

// The C runtime's standard output into a file from `begin` until `end`, which puts it back and hands over what was written.
class StdoutCapture {
public:
    StdoutCapture() = default;
    ~StdoutCapture();
    StdoutCapture(const StdoutCapture&) = delete;
    StdoutCapture& operator=(const StdoutCapture&) = delete;
    [[nodiscard]] bool begin(std::string_view file);  // false: nothing redirected
    [[nodiscard]] bool end(std::string& out);         // the file is removed
private:
    int file_ = -1;
    int saved_ = -1;
    std::string path_;
};

class MountedTree;

// A read-only memory-mapped file; the mapping stays valid until the object is destroyed or moved from.
// Below a mount the tree's bytes in place where it maps them (an APK's stored entry), else a copy read into memory.
class MappedFile {
public:
    MappedFile() = default;
    ~MappedFile();
    MappedFile(MappedFile&& o) noexcept;
    MappedFile& operator=(MappedFile&& o) noexcept;
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    [[nodiscard]] bool open(std::string_view path);
    // The file as the trees beneath the mount at `root` answer it, that mount and every one below it left out: a mount's own read.
    [[nodiscard]] bool open_beneath(std::string_view path, std::string_view root);
    void close() noexcept;
    [[nodiscard]] bool is_open() const noexcept { return data_ != nullptr; }
    [[nodiscard]] std::span<const std::uint8_t> bytes() const noexcept JAGE_LIFETIMEBOUND { return {data_, size_}; }
    // The pages of `size` bytes from `offset` leave the process's memory where the system maps the file (POSIX; nothing on Windows or for a copy):
    // the next read takes them from the system's cache again. For bytes read once, a file hashed or a package copied out.
    void unload(std::size_t offset = 0, std::size_t size = ~std::size_t{0}) const noexcept;
    // The system is asked to bring these bytes into its file cache in large pieces and may answer before they are there; a hint, so nothing fails.
    void read_ahead(std::size_t offset = 0, std::size_t size = ~std::size_t{0}) const noexcept;

private:
    [[nodiscard]] bool open_file(std::string_view path);  // the system's file, no mount asked
    const std::uint8_t* data_ = nullptr;
    std::size_t size_ = 0;
    void* handle_ = nullptr;  // Win32 mapping handle; unused on POSIX
    std::shared_ptr<const void> keep_;  // a mount's bytes: what keeps them alive; nothing to unmap
    std::shared_ptr<const MountedTree> tree_;  // the mount whose map() answered the bytes; null for a copy and for the system's file
};

// A read-only file tree mounted at a directory (a built game's packs, manual 28): reads, stats and listings
// below the mount root are answered by the tree, writes there fail. Paths it takes are relative, "" is the root.
class MountedTree {
public:
    virtual ~MountedTree() = default;
    [[nodiscard]] virtual bool read(std::string_view relative, std::vector<std::uint8_t>& out) const = 0;
    [[nodiscard]] virtual bool stat(std::string_view relative, FileInfo& out) const = 0;
    [[nodiscard]] virtual bool list(std::string_view relative, std::vector<FileInfo>& out) const = 0;  // sorted by name
    // A hint from a background reader. A tree can keep verified copies for the first reads.
    static constexpr std::size_t kPrefetchLimit = 64;
    virtual void prefetch(std::span<const std::string> paths) const;
    // Files somebody reads soon, in the order he wants them: the tree asks for the bytes of the first ones, up to `limit` and one file at least, in as few
    // reads as its layout allows, and waits for none. `asked` takes each file's bytes; returns how many files it went through, 0 by default.
    virtual std::size_t read_ahead_files(std::span<const std::string> paths, std::uint64_t limit, std::span<std::uint64_t> asked) const;
    struct Head { std::string path; std::vector<std::uint8_t> bytes; };
    virtual void read_heads(std::span<Head>) const {}
    [[nodiscard]] virtual bool read_range(std::string_view relative, std::uint64_t offset, std::size_t count,
                                          std::vector<std::uint8_t>& out, std::string& error) const;
    // A file's bytes in place and what keeps them valid; false where the tree has no such view (MappedFile then reads a copy).
    [[nodiscard]] virtual bool map(std::string_view relative, std::span<const std::uint8_t>& bytes, std::shared_ptr<const void>& keep) const;
    // Bytes map() answered leave the process's memory where the tree maps a file (MappedFile::unload); nothing by default.
    virtual void unload(std::span<const std::uint8_t> bytes) const noexcept;
    // Bytes map() answered are asked for ahead of their read where the tree maps a file (MappedFile::read_ahead); nothing by default.
    virtual void read_ahead(std::span<const std::uint8_t> bytes) const noexcept;
    // What a reader adds to the line of a file it misses below this tree; empty by default.
    [[nodiscard]] virtual std::string miss_note() const;
    // How often the tree grew since it was made: a reader that keeps what it read keys it on the tree and this.
    [[nodiscard]] std::uint64_t revision() const noexcept { return revision_.load(std::memory_order_acquire); }
    // The tree answers more files than before: the watchers of every root it is mounted at run on this thread, then the revision goes up.
    void grew() const;
private:
    mutable std::atomic<std::uint64_t> revision_{0};
};
// A callback the growth of a mounted tree runs (MountedTree::grew); it stops when the handle is dropped, which waits for a call in progress.
class MountWatch {
public:
    MountWatch() = default;
    ~MountWatch();
    MountWatch(MountWatch&& o) noexcept;
    MountWatch& operator=(MountWatch&& o) noexcept;
    MountWatch(const MountWatch&) = delete;
    MountWatch& operator=(const MountWatch&) = delete;
    void reset() noexcept;
    [[nodiscard]] explicit operator bool() const noexcept { return state_ != nullptr; }
    struct State;
private:
    friend MountWatch watch_mount(std::string_view path, std::function<void()> callback);
    std::shared_ptr<State> state_;
};
// `callback` runs whenever the tree mounted at or above `path` at that moment grows; never from inside a call of the tree.
[[nodiscard]] MountWatch watch_mount(std::string_view path, std::function<void()> callback);
// The revision of the tree that answers `path`; 0 below no mount.
[[nodiscard]] std::uint64_t mount_revision(std::string_view path);
// The miss note of the tree that answers `path` (MountedTree::miss_note); empty below no mount.
[[nodiscard]] std::string mount_miss_note(std::string_view path);
// The packs whose sealed parts the read-only mount `root` lies below answers: the folders of `<root>/sealed/` in name order; none for a writable folder.
[[nodiscard]] std::vector<std::string> sealed_parts(std::string_view root);
// The deepest mount whose root holds a path answers it: a tree mounted inside another one shadows it below its root.
void mount(std::string_view root, std::shared_ptr<const MountedTree> tree);
void unmount(std::string_view root);
// The root of the read-only mount a path lies below, empty when the path is writable as far as mounts go.
[[nodiscard]] std::string read_only_root(std::string_view path);
// MountedTree::read_ahead_files of the tree that answers the first path; the files of another one, or of none, count as gone through.
[[nodiscard]] std::size_t read_ahead_files(std::span<const std::string> paths, std::uint64_t limit, std::span<std::uint64_t> asked);
// A sibling file for an executable: write_file creates files without the executable bit.
[[nodiscard]] bool set_executable(std::string_view path);
// No write for anyone: POSIX clears the write bits, Windows sets the read-only attribute, which remove_directory clears.
[[nodiscard]] bool set_read_only(std::string_view path);
// Readable and writable by its owner only: POSIX mode 0600, a directory 0700; Windows the user as owner, a list of the user alone inherited by nothing above
// it and a file's read-only attribute cleared, through handles of the name (no reparse point); an owner other than the user or a group the process may own with fails.
[[nodiscard]] bool set_owner_only(std::string_view path);
// The path itself, never what a link names, is the effective user's alone, from one descriptor: POSIX owned by geteuid, no group or other bits, no
// Apple ACL entry; Windows no reparse point, owned by the user (or Administrators while acting as one, manual 04), a protected list of the user alone.
[[nodiscard]] bool is_owner_only(std::string_view path);
// Whether something is at the path itself whose owner is neither this user nor, on Windows, a group the process may own with, or whose owner Windows does not
// show it: what create_private_directories and set_owner_only refuse with an Error, asked without one.
[[nodiscard]] bool owned_by_another(std::string_view path);
// The process user's SID as text (S-1-5-21-...), the owner is_owner_only asks for on Windows; empty on other systems.
[[nodiscard]] std::string process_user_sid();
// Checks and reads through one descriptor: a regular file at the name itself (no link followed), owner-only as is_owner_only says, at most
// `max_bytes`; a file swapped after a check by path cannot be read in its place.
[[nodiscard]] bool read_owner_only_bounded(std::string_view path, std::uint64_t max_bytes, std::vector<std::uint8_t>& out);

namespace detail {
// Names and directory flags only, in any order. No timestamps or sizes are needed.
[[nodiscard]] bool list_names(std::string_view path, std::vector<FileInfo>& out);
class BeneathMountScope {
public:
    explicit BeneathMountScope(std::string_view root);
    ~BeneathMountScope();
    BeneathMountScope(const BeneathMountScope&) = delete;
    BeneathMountScope& operator=(const BeneathMountScope&) = delete;
private:
    std::string root_;
    const std::string* previous_;
};
// The mount that answers for `path` and the path below its root; every backend's file functions ask it first.
struct MountHit {
    std::shared_ptr<const MountedTree> tree;
    std::string relative;
    std::string root;
    explicit operator bool() const noexcept { return tree != nullptr; }
};
[[nodiscard]] MountHit mounted(std::string_view path);
// The deepest mount for `path` other than the one at `root` and those below it.
[[nodiscard]] MountHit mounted_beneath(std::string_view path, std::string_view root);
[[nodiscard]] bool mount_read(const MountHit& m, std::vector<std::uint8_t>& out);
[[nodiscard]] bool mount_stat(const MountHit& m, FileInfo& out);
[[nodiscard]] bool mount_is_directory(const MountHit& m);
// `tree` is the mount when its own map() answered, null for the copy read in its place.
[[nodiscard]] bool mount_map(const MountHit& m, const std::uint8_t*& data, std::size_t& size, std::shared_ptr<const void>& keep, std::shared_ptr<const MountedTree>& tree);
// The whole pages of a read-only file mapping that hold `bytes` leave the process's memory (madvise; nothing on Windows). Never for memory of the heap.
void unload_pages(std::span<const std::uint8_t> bytes) noexcept;
// The same pages are read into the system's file cache (madvise, PrefetchVirtualMemory). Never for memory of the heap.
void read_ahead_pages(std::span<const std::uint8_t> bytes) noexcept;
// Tests only: what volume_of answers for `folder` while it is there; an empty one ends it.
void set_volume(std::string_view folder, std::string_view id);
// A write below a mount: false, and a warning that names the path and the read-only mount it lies below.
[[nodiscard]] bool refuse_write(const MountHit& m, std::string_view path, std::string_view what);
[[nodiscard]] bool newer_engine_wrote(std::string_view path, std::string* why = nullptr);
[[nodiscard]] bool read_head(std::string_view path, std::size_t bytes, std::string& out);
#if !defined(_WIN32)
// Tests only, null otherwise: asked before each attempt of resolved_path, true makes that attempt answer EINVAL as macOS 26 does while a rename replaces a link on the path.
void set_resolve_fault(bool (*fault)()) noexcept;
// Tests only, null otherwise: asked before each attempt of a call that a signal may end, by the call's name ("opendir", "fdopendir", "readdir",
// "fsync", "F_FULLFSYNC", "mkstemp"; "close" once the file is closed); true makes that attempt answer EINTR.
void set_interrupt_fault(bool (*fault)(const char* call)) noexcept;
#else
// Since the process started: read_file_below's opens retried on a sharing violation or a denied access, replaces that needed a non-POSIX rename.
struct ReplaceCounts { std::uint64_t read_retries = 0, rename_fallbacks = 0; };
[[nodiscard]] ReplaceCounts replace_counts() noexcept;
// Tests only: every path at or below `folder` answers as on a volume that is not there, what is open stays open; an empty one brings it back.
void set_gone_folder(std::string_view folder);
#endif
// What is at `path` itself, a link there not followed; Reparse a Windows reparse point of another tag, Unknown when the system cannot say (no permission), Invalid for a name it cannot hold.
enum class EntryKind : std::uint8_t { Missing, Plain, Link, Unknown, Invalid, Reparse };
[[nodiscard]] EntryKind entry_kind(std::string_view path);
#if defined(_WIN32)
// A file a start may name: a plain one, or a link or a Store alias to one, whose `target` is the file it leads to; false for a folder and a link or an alias to none.
[[nodiscard]] bool linked_program(std::string_view path, std::string& target);
// The volume serial and file index of what `path` opens, links followed: the same under every name; false when it does not open or the volume gives no lasting index.
[[nodiscard]] bool disk_number(std::string_view path, std::uint64_t& volume, std::uint64_t& file);
#endif
// The root as path_inside takes it, for ResolvedRoot alone: Missing when nothing is there, Unresolvable when something is there that does not resolve or, on Windows, a name the system cannot hold.
enum class RootResolve : std::uint8_t { Resolved, Missing, Unresolvable };
[[nodiscard]] RootResolve resolve_root(std::string_view root, std::string& resolved);
// A value as path_inside's errors name it: quoted, bytes below 0x20 and 0x7F as \xNN.
[[nodiscard]] std::string quoted(std::string_view value);
// `resolved` equal to `root` or below it after a "/", a drive letter in any case: path_inside's "inside".
[[nodiscard]] bool root_contains(std::string_view resolved, std::string_view root) noexcept;
// Called by write_file_below before it opens the root, so a test can change the tree between a check and the write.
void set_write_below_pause(void (*pause)(void*), void* user) noexcept;
void write_below_pause() noexcept;
// Called by remove_file, remove_link and HeldFolder's removals with the path before they remove it, so a test can change the tree in between.
void set_remove_pause(void (*pause)(void*, std::string_view), void* user) noexcept;
void remove_pause(std::string_view path) noexcept;
// Called by write_file and HeldFolder's writes with the path before they write, so a test can change the tree in between.
void set_write_pause(void (*pause)(void*, std::string_view), void* user) noexcept;
void write_pause(std::string_view path) noexcept;
// Called on the flushing thread before a file or folder is flushed, so a test can count flushes and make each one slow.
void set_flush_pause(void (*pause)(void*, std::string_view), void* user) noexcept;
void flush_pause(std::string_view path) noexcept;
// Called by a log's own thread before each of its writes, so a test can make the log's disk slow.
void set_append_pause(void (*pause)(void*, std::string_view), void* user) noexcept;
void append_pause(std::string_view path) noexcept;
// Tests only, null otherwise: true for a folder breaks its listing off after the first entry, as a read error of the volume does.
void set_listing_fault(bool (*fault)(std::string_view folder)) noexcept;
[[nodiscard]] bool listing_breaks(std::string_view folder) noexcept;
// Tests only, null otherwise: true for a path makes the look at that entry of a listing fail once, as a network volume does for a moment (POSIX).
void set_look_fault(bool (*fault)(std::string_view path)) noexcept;
[[nodiscard]] bool look_fails(std::string_view path) noexcept;
// What a refusal to write `bytes` to `path` adds when the disk is full: ": its disk is full, 0.3 MB free", else nothing.
[[nodiscard]] std::string full_disk(std::string_view path, std::uint64_t bytes);
bool refuse_full_disk(std::string_view path, std::uint64_t bytes);  // false; a full disk is an Error that names the path
// Tests only: the free bytes full_disk and free_disk_seen read in place of the system's; a negative count gives the system's back.
void set_free_disk_bytes(std::int64_t bytes) noexcept;
[[nodiscard]] bool free_disk_seen(std::string_view folder, std::uint64_t& out);
// The file functions' work at `path` done through the held folder a WritesThrough has over it, which stays until the work ends; empty for
// any other path and inside such work. A refusal is a warning that names the path and why.
[[nodiscard]] std::optional<bool> route_write(std::string_view path, std::span<const std::uint8_t> data);
[[nodiscard]] std::optional<bool> route_create(std::string_view path, std::span<const std::uint8_t> data, bool* exists_out);
[[nodiscard]] std::optional<bool> route_copy(std::string_view from, std::string_view to, bool* cloned);
[[nodiscard]] std::optional<bool> route_make(std::string_view path);
[[nodiscard]] std::optional<bool> route_executable(std::string_view path);
[[nodiscard]] std::optional<bool> route_remove(std::string_view path, bool folder);
[[nodiscard]] std::optional<bool> route_remove_tree(std::string_view path);
// `relative` split at its last "/" into the folder, a view of it (empty at the top), and the name; false when the name names no entry.
[[nodiscard]] bool split_below(std::string_view relative, std::string_view& folder, std::string& leaf);
// IsReparseTagNameSurrogate: the tag of a Windows link, junction or other reparse point that names another file, never a cloud placeholder's.
[[nodiscard]] constexpr bool reparse_tag_names_another(std::uint32_t tag) noexcept { return (tag & 0x20000000u) != 0; }
#if defined(_WIN32)
[[nodiscard]] std::string volume_serial(std::string_view folder);  // of the drive the folder lies on, empty when it does not open
#endif
}  // namespace detail

// An app the system installed as one package (Android's APK): its layout and its native libraries as mounted read-only
// trees, and the package file; all empty where the app is a folder of files (manual 04, "Android").
struct PackageRoots {
    std::string layout;     // the built game's layout: player.json, manifest.json, packs/
    std::string libraries;  // where the package's native libraries are mounted; the manifest's ../lib/<abi>/<file>
    std::string archive;    // the package file the libraries are read from
};
[[nodiscard]] PackageRoots package_roots();
void set_package_roots(PackageRoots roots);

// Well-known directories, created on first use where the platform allows it.
[[nodiscard]] std::string executable_path();
[[nodiscard]] std::string executable_directory();
// A program loaded into another's process (a screensaver bundle) names its own image, before anything looks beside the program.
void set_executable_path(std::string_view path);
[[nodiscard]] std::string current_directory();
// Makes `path` the process's working directory.
[[nodiscard]] bool set_current_directory(std::string_view path);
// A path against the working directory, normalized: an absolute one (is_absolute) keeps its root, any other is joined to `current_directory()`; empty stays empty.
[[nodiscard]] std::string absolute_path(std::string_view path);
[[nodiscard]] std::string temp_directory();
// The temp folders of a program begin with this.
inline constexpr std::string_view kTempPrefix = "jage-p-";
// This process's own temp folder "<temp>/jage-p-<pid>-<seq>-process", made on its first call, the same path after it, removed at its exit;
// a child made by fork gets its own. Kept under JAGE_KEEP_TEST_TEMP=1; what an exit cannot remove, the next process's sweep does.
[[nodiscard]] std::string process_temp_directory();
// The path process_temp_directory() makes, for a frame that hands it to a job: nothing is made or swept here.
[[nodiscard]] std::string process_temp_path();
// Removes dead processes' "<temp>/<prefix><pid>-*" folders, skipping any folder with ".jage-keep" and skipping "jage-t-cmake-*".
void sweep_dead_temp_dirs(std::string_view prefix = kTempPrefix) noexcept;

// A unique temp folder "<temp>/<prefix><pid>-<seq>-<tag>" removed on exit; honours JAGE_KEEP_TEST_TEMP=1. The first of a process
// sweeps dead owners' "<prefix>", "clr-debug-pipe-" and "dotnet-diagnostic-" entries.
class ScopedTempDir {
public:
    [[nodiscard]] static ScopedTempDir private_in(std::string_view folder, std::string_view tag);
    explicit ScopedTempDir(std::string_view tag, bool create_now = true, std::string_view prefix = kTempPrefix, bool emit_kept = true);
    ScopedTempDir(ScopedTempDir&& other) noexcept;
    ScopedTempDir& operator=(ScopedTempDir&& other) noexcept;
    ScopedTempDir(const ScopedTempDir&) = delete;
    ScopedTempDir& operator=(const ScopedTempDir&) = delete;
    ~ScopedTempDir();

    [[nodiscard]] const std::string& path() const noexcept JAGE_LIFETIMEBOUND { return path_; }
    [[nodiscard]] std::string child(std::string_view relative) const;
    [[nodiscard]] bool create();
    [[nodiscard]] bool remove_now();
    [[nodiscard]] bool kept() const noexcept { return kept_; }
private:
    ScopedTempDir() = default;
    void cleanup() noexcept;
    std::string path_;
    bool emit_kept_ = true;
    bool kept_ = false;
};
// JAGE_USER_DATA_DIR when it names an absolute folder: the root user_data_directory and user_local_data_directory take in place of the system's; empty otherwise.
[[nodiscard]] std::string user_data_root_override();
[[nodiscard]] std::string user_home_directory();  // the person's own folder; empty where the system names none
[[nodiscard]] std::string user_pictures_directory();  // the person's pictures folder; empty where the system names none
[[nodiscard]] std::string user_data_directory(std::string_view app);   // saves, preferences; only named: who writes the first file makes the folder
[[nodiscard]] std::string user_cache_directory(std::string_view app);  // derivation cache; made
[[nodiscard]] std::string user_local_data_directory(std::string_view app);  // data that stays on this machine: Windows LocalAppData, elsewhere user_data_directory; only named
// Platform backup-exclusion flag on a file or folder (Apple NSURLIsExcludedFromBackupKey; no-op returning true elsewhere).
[[nodiscard]] bool set_excluded_from_backup(std::string_view path, bool excluded);
// Reads the platform backup-exclusion flag on a file or folder (false when unset or unsupported).
[[nodiscard]] bool is_excluded_from_backup(std::string_view path);
// True when the running Apple bundle Info.plist carries a JageStorage dictionary; false elsewhere.
[[nodiscard]] bool bundle_has_storage_attributes() noexcept;
// Applies backup-exclusion flags (cache folder, jage-storage when backup_saves is false, and clean relative paths under data_dir).
[[nodiscard]] bool apply_storage_backup_attributes(std::string_view data_dir, std::string_view cache_dir,
                                                   bool exclude_cache_from_backup, bool backup_saves,
                                                   std::span<const std::string> exclude_from_backup);
// Reads JageStorage from an Apple bundle Info.plist (or the running bundle when plist_path is empty) and applies backup exclusions.
[[nodiscard]] bool apply_bundle_storage_attributes(std::string_view data_dir, std::string_view cache_dir,
                                                   std::string_view plist_path = {});

// The engine's own folder of the user.
#if defined(__APPLE__) || defined(_WIN32)
inline constexpr std::string_view kEngineFolder = "JAGE";
#else
inline constexpr std::string_view kEngineFolder = "jage";
#endif
[[nodiscard]] std::string engine_data_directory();        // below user_data_directory: engines, editor state, saves of tools
[[nodiscard]] std::string engine_local_data_directory();  // below user_local_data_directory
[[nodiscard]] std::string engine_cache_directory();       // below user_cache_directory
// Makes the folder `file` lies in; the engine's own data folder also under a confinement, whose guard opens only what lies below it.
[[nodiscard]] bool make_folder_of(std::string_view file);

// Path helpers on the UTF-8 forward-slash form; on Windows a backslash separates names too.
[[nodiscard]] std::string join(std::string_view a, std::string_view b);
[[nodiscard]] std::string_view file_name(std::string_view path JAGE_LIFETIMEBOUND) noexcept;
[[nodiscard]] std::string_view extension(std::string_view path JAGE_LIFETIMEBOUND) noexcept;  // including the dot, empty when none
[[nodiscard]] std::string_view parent_path(std::string_view path JAGE_LIFETIMEBOUND) noexcept;
[[nodiscard]] std::string normalize(std::string_view path);  // forward slashes, no trailing slash, "." and ".." folded
// normalize by the host's own separators: a backslash stays a letter of a name on POSIX, so the result is the place the system opens.
[[nodiscard]] std::string normalize_as_used(std::string_view path);
[[nodiscard]] bool is_file_url(std::string_view text) noexcept;
// The path git opens for a file:// URL: the percent escapes read once, a host dropped on POSIX and kept as "//host/path" on Windows.
// False with the reason for a URL without a path, or with a host in brackets, after which git takes the path wherever it stands.
[[nodiscard]] bool file_url_path(std::string_view url, std::string& path, std::string& error);
[[nodiscard]] std::string file_url(std::string_view path);  // the file:// URL of an absolute path, what a URL reads as more than a character escaped
// The OS's spelling of an existing path, empty when it does not exist: `realpath` on POSIX, asked again on EINVAL (macOS 26 while a link on the path is renamed over), `_wfullpath` on Windows.
[[nodiscard]] std::string canonical_path(std::string_view path);
// True when the path itself is a symbolic link (lstat) or, on Windows, a symlink/junction reparse point (IO_REPARSE_TAG_SYMLINK or IO_REPARSE_TAG_MOUNT_POINT); false for other reparse points and mounted paths.
[[nodiscard]] bool is_link(std::string_view path);
// The path with every link and junction resolved, forward slashes; empty when it does not exist.
[[nodiscard]] std::string resolved_path(std::string_view path);
// A link at `link` to the folder `target` (absolute, or relative to the link's folder): a symbolic link on POSIX, a junction on Windows, neither needs a privilege;
// a refusal leaves its cause in errno or GetLastError.
[[nodiscard]] bool create_directory_link(std::string_view target, std::string_view link);
// A symbolic link naming `target` (relative to the link's folder or absolute); on Windows only without a privilege (developer mode), else false.
[[nodiscard]] bool create_symlink(std::string_view target, std::string_view link);
// Named pipes (mkfifo): false on Windows and where the platform lacks them (manual 01, "External platforms"), and make_fifo then refuses.
[[nodiscard]] bool fifos_available() noexcept;
[[nodiscard]] bool make_fifo(std::string_view path);
// The target a link or junction at `link` stores, read without following it: readlink on POSIX, the reparse data's print name on Windows, so a junction
// this process may not traverse (error 448, an untrusted mount point) still reads; false when `link` is no link.
[[nodiscard]] bool read_directory_link(std::string_view link, std::string& target);
// Removes a link or junction itself, never what it points at.
[[nodiscard]] bool remove_link(std::string_view link);
// Points the link at `target` with no moment in which `link` is missing: on POSIX a new link beside it renamed over it, on Windows the junction's
// reparse data rewritten in place on the open junction (FSCTL_SET_REPARSE_POINT with the same tag); made new when there is none.
[[nodiscard]] bool retarget_directory_link(std::string_view target, std::string_view link);
// The owner's execute bit of a file; false on Windows, which runs any .exe.
[[nodiscard]] bool is_executable(std::string_view path);
// The bytes this user may still write on the volume that holds the existing folder `path`.
[[nodiscard]] bool free_disk_bytes(std::string_view path, std::uint64_t& out);

// Paths below a root (manual 04, "Paths below a root"): the lexical rules of a system's paths and the checked join.
enum class PathForm : std::uint8_t { Posix, Windows, NamedVolumes };
[[nodiscard]] PathForm host_path_form() noexcept;
// True when the platform's file system qualifies absolute paths with a volume prefix (<name>:/...).
[[nodiscard]] bool named_volumes_available() noexcept;
// Byte length of a leading "<name>:/" volume prefix when named_volumes_available() is true ("vol:/a" -> 5), else 0.
[[nodiscard]] std::size_t volume_prefix_length(std::string_view path) noexcept;
// Overrides named_volumes_available() for the scope and restores the previous value on destruction.
class ScopedNamedVolumes {
public:
    explicit ScopedNamedVolumes(bool enabled) noexcept;
    ~ScopedNamedVolumes();
    ScopedNamedVolumes(const ScopedNamedVolumes&) = delete;
    ScopedNamedVolumes& operator=(const ScopedNamedVolumes&) = delete;
private:
    bool previous_;
};
enum class FolderItself : std::uint8_t { Refused, Allowed };
// A leading "/", a volume prefix when named volumes are declared, or under the Windows form a leading "\" and a drive, "C:x" included.
[[nodiscard]] bool is_absolute(std::string_view path) noexcept;
[[nodiscard]] bool is_absolute(std::string_view path, PathForm form) noexcept;
// `relative` as "a/b" with "." and inner ".." folded, no disk asked; false with `error` naming the path and the rule it broke.
[[nodiscard]] bool fold_relative(std::string_view relative, std::string& folded, std::string& error, FolderItself itself = FolderItself::Refused);
[[nodiscard]] bool fold_relative(std::string_view relative, std::string& folded, std::string& error, FolderItself itself, PathForm form);
// Why path_inside refused, by cause; a value, never parsed from the text.
enum class PathRefusal : std::uint8_t {
    None,
    RootUnresolved,  // the root never resolved, no longer resolves to itself (became a link, was moved), or cannot be examined
    RootMissing,     // the root does not exist, or none was given
    Climbs,          // a ".." climbs out, or the value is absolute
    Leaves,          // a part is a link that resolves outside the root, or a dangling link
    Unexaminable,    // a part exists but cannot be examined or resolved
    WindowsName,     // under the Windows form: a name that cannot exist on Windows (rule W)
    Nul,             // a NUL byte in the value
    FolderItself     // the value names the root itself where an entry is asked for
};
// fold_relative, then no link on the way and nothing that exists may resolve outside `root`, the caller's resolved_path of the root.
[[nodiscard]] bool path_inside(std::string_view root, std::string_view relative, std::string& full, std::string& error, FolderItself itself = FolderItself::Refused);
// fold_relative with the class of a refusal in `why` (None when accepted): host form (with named volumes when declared) or explicit `form`.
[[nodiscard]] bool fold_relative(std::string_view relative, std::string& folded, std::string& error, FolderItself itself, PathRefusal& why);
[[nodiscard]] bool fold_relative(std::string_view relative, std::string& folded, std::string& error, FolderItself itself, PathForm form, PathRefusal& why);
// The same, with the class of a refusal in `why` (None when accepted).
[[nodiscard]] bool path_inside(std::string_view root, std::string_view relative, std::string& full, std::string& error, FolderItself itself, PathRefusal& why);

}  // namespace jage::platform
