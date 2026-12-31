#pragma once
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/share.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

// The seam between the consumer and a system's gallery and share sheet (manual 04, "Gallery and share sheet"); a port registers its own.
namespace jage::platform::share {

struct SaveRequest {
    RequestId id = 0;
    std::string path;  // absolute, an existing file
    std::string name;  // the gallery's file name with its extension
    std::string mime;
    Media media = Media::Image;
    std::string album;  // checked; empty: none
};

struct SheetRequest {
    RequestId id = 0;
    std::string subject, text;
    std::vector<std::string> paths, mimes;  // absolute, existing files
};

// Every call comes from the consumer's thread; none waits for the system. Each request ends with one report().
class SystemBackend {
public:
    virtual ~SystemBackend() = default;
    [[nodiscard]] virtual std::string_view name() const noexcept = 0;  // "android", "ios", ...
    virtual void capabilities(bool& gallery, bool& sheet, std::string& reason) = 0;
    // Whether a save may name an album; a backend without albums refuses one with the reason.
    virtual bool albums(std::string& reason) {
        reason = "this gallery backend files no item into an album";
        return false;
    }
    virtual void save(const SaveRequest& r) = 0;
    virtual void open(const SheetRequest& r) = 0;
    virtual void pump() {}  // the backend's own work, at each poll() while a request is open
};

using SystemBackendFactory = std::unique_ptr<SystemBackend> (*)();
// A port's backend in place of the build's own; called from its external registration, before the first use.
void register_system_backend(SystemBackendFactory factory) noexcept;

// From any thread, also from inside a call above: the open request's outcome; a report for another id is dropped.
void report(RequestId id, Outcome outcome, std::string detail);
// The same, for a save that named an album and went in without it: why, one line.
void report(RequestId id, Outcome outcome, std::string detail, std::string album_skipped);

}  // namespace jage::platform::share

JAGE_FP_STRICT_END
