#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The system photo gallery and share sheet (manual 04, "Gallery and share sheet"): Android and iOS; elsewhere NotSupported.
namespace jage::platform::share {

enum class Backend : std::uint8_t { System, Null };  // System: the platform's own; Null: scripted, for tests
enum class Status : std::uint8_t { Ok, NotSupported, Busy, InvalidRequest, NoFile };
enum class Media : std::uint8_t { Image, Video };
// Every accepted request ends with exactly one outcome; a refused one has none.
enum class Outcome : std::uint8_t { Saved, Shared, Dismissed, Denied, Failed };
[[nodiscard]] std::string_view status_name(Status s) noexcept;  // "ok", "not-supported", ...
[[nodiscard]] std::string_view outcome_name(Outcome o) noexcept;
[[nodiscard]] std::string_view media_name(Media m) noexcept;

inline constexpr std::size_t kMaxFiles = 8;
inline constexpr std::size_t kMaxSubjectBytes = 1024;
inline constexpr std::size_t kMaxTextBytes = 65536;
inline constexpr std::size_t kMaxNameBytes = 200;
inline constexpr std::size_t kMaxAlbumBytes = 100;

struct GalleryItem {
    std::string path;  // a PNG or JPEG image or an MP4 or MOV video; relative: below platform::shared_data_path()
    std::string name;  // the file name the gallery shows, no folder; empty: the file's own; without an extension it takes the file's
    std::optional<std::string> album = std::nullopt;  // the album it goes into, made on first use; none: the gallery's top level
};

struct Sheet {
    std::string subject;             // what a mail target takes as its subject; may be empty
    std::string text;                // UTF-8, may be empty when there are files
    std::vector<std::string> files;  // at most kMaxFiles, paths as GalleryItem::path
};

using RequestId = std::uint64_t;  // from 1, never reused in a process

struct Event {
    RequestId id = 0;
    Outcome outcome = Outcome::Failed;
    std::string detail;  // Saved: the gallery's id of the item; Shared: the target the system names, may be empty; Denied, Failed: why
    std::string album_skipped{};  // Saved with an album named: why the item went in without it; empty when it went into the album
};

struct Availability {
    bool gallery = false, sheet = false;
    bool album = false;        // a save may name an album
    std::string_view backend;  // "android", "ios", "null", "none"
    std::string reason;        // why the gallery or the sheet is missing, one line
    std::string album_reason;  // why albums are missing, one line
};

// One thread at a time, the consumer (the frame thread or a tool's main thread):
void select(Backend b);  // a request open on the old backend ends with Failed
[[nodiscard]] Backend selected() noexcept;
[[nodiscard]] Availability availability();
// One request is open at a time: Busy until its event is polled. The gallery asks for its permission first where the system has one.
[[nodiscard]] Status save_to_gallery(const GalleryItem& item, RequestId* id = nullptr);
[[nodiscard]] Status open_sheet(const Sheet& sheet, RequestId* id = nullptr);
[[nodiscard]] bool busy() noexcept;
bool poll(Event& out);  // runs the backend's own work, then takes the oldest event; false when none
void shutdown();        // drops the backend and what is open; a later call starts again

// The checks the calls above make, without a backend: the resolved paths, the media kind, the MIME types.
[[nodiscard]] Status check_item(const GalleryItem& item, std::string& path, std::string& name, Media& media, std::string& error);
[[nodiscard]] Status check_album(std::string_view album, std::string& error);  // non-empty, at most kMaxAlbumBytes, one folder name
[[nodiscard]] Status check_sheet(const Sheet& sheet, std::vector<std::string>& paths, std::string& error);
[[nodiscard]] std::string_view mime_type(std::string_view path) noexcept;  // by the extension; application/octet-stream for others

}  // namespace jage::platform::share

namespace jage::platform::share::null_backend {  // tests and `Share.Null` of the C# surface

struct Config {
    bool gallery = true, sheet = true, album = true;
    std::string reason;          // why one is missing
    std::string album_skip;      // non-empty: a save naming an album ends Saved with this as its album_skipped
    bool hold = false;           // false: the outcome at once; true: open until complete()
    Outcome save = Outcome::Saved, share = Outcome::Shared;
    std::string detail;          // empty: "null:<id>" for Saved, "null" for Shared
};
void configure(const Config& c);  // an open request ends with Failed
bool complete(Outcome o, std::string_view detail);  // the held request; false when none
struct Received {
    std::uint32_t saves = 0, sheets = 0;
    std::string path, name, mime;  // the last save, resolved
    std::string album;             // the last save's album; empty: none
    Media media = Media::Image;
    std::string subject, text;     // the last sheet
    std::vector<std::string> files, mimes;
};
[[nodiscard]] Received received();

}  // namespace jage::platform::share::null_backend

JAGE_FP_STRICT_END
