#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

#include "jage/platform/file.hpp"

// The digests of files read before, kept beside a project's build: a file whose times, size and place are as they were is not read again.
namespace jage::scripting {
struct FileDigest {
    std::string raw, lf;       // SHA-256 of the bytes, and of the bytes with each CR LF as LF when there is no NUL byte
    std::string content;       // xxh64 of the bytes, 16 hex digits
};

class FileDigests {
public:
    // An empty `file` keeps nothing beyond this object.
    explicit FileDigests(std::string file = {}, bool fresh = false);
    // Null when the file does not read. A change of the file between two calls is seen by its identity.
    [[nodiscard]] const FileDigest* of(const std::string& path);
    void save();  // what changed, whole and by rename, over what was saved since; a failure leaves the old record, which only costs reads
    // Whether a digest read at `seen_ns` still holds while the file is `id`: any write since must have given it another change time.
    [[nodiscard]] static bool trusted(const platform::FileIdentity& id, std::int64_t seen_ns);
    [[nodiscard]] std::uint64_t checked() const noexcept { return checked_; }
    [[nodiscard]] std::uint64_t read() const noexcept { return read_; }

private:
    struct Known {
        platform::FileIdentity id;
        std::int64_t seen_ns = 0;  // the wall clock before the bytes were read
        std::int64_t used_ns = 0;
        FileDigest digest;
    };
    [[nodiscard]] std::map<std::string, Known> load() const;
    [[nodiscard]] bool local(const std::string& path, std::uint64_t volume);  // a share may answer a file's old times for seconds
    std::string file_;
    std::int64_t born_ns_ = 0;
    bool fresh_ = false;
    std::map<std::string, Known> known_;
    std::map<std::uint64_t, bool> local_;      // by volume
    std::map<std::string, FileDigest> links_;  // read each time: a link has no identity of its own
    std::uint64_t checked_ = 0, read_ = 0;
    bool changed_ = false;
};
}  // namespace jage::scripting
