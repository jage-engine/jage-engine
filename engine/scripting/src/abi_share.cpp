// The gallery and share sheet rows of the ABI table (manual 22, "Engine services"; manual 04, "Gallery and share sheet").
#include <algorithm>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/share.hpp"
#include "jage/scripting/abi.h"
#include "jage/scripting/text_output.hpp"

namespace jage::scripting {
namespace {

namespace sh = platform::share;

std::string_view view(const char* text, std::uint32_t length) { return text != nullptr ? std::string_view(text, length) : std::string_view(); }

void share_select(std::uint32_t backend) { sh::select(backend == 1 ? sh::Backend::Null : sh::Backend::System); }

std::uint32_t share_state() {
    const sh::Availability a = sh::availability();
    return (a.gallery ? JAGE_SHARE_GALLERY : 0u) | (a.sheet ? JAGE_SHARE_SHEET : 0u) | (a.album ? JAGE_SHARE_ALBUM : 0u) | (sh::busy() ? JAGE_SHARE_OPEN : 0u);
}

// The one event whose detail did not fit the caller's buffer; the caller asks again at once.
struct Held {
    sh::Event event;
    bool held = false;
    std::string album_skipped;  // of the event taken last
};
Held& held() {
    static Held h;
    return h;
}

std::uint32_t share_text_snapshot(std::uint32_t which, char** text) {
    if (text != nullptr) *text = nullptr;
    TextOutput out{nullptr, 0, text};
    if (which == JAGE_SHARE_TEXT_BACKEND) return out.copy(sh::availability().backend);
    if (which == JAGE_SHARE_TEXT_REASON) return out.copy(sh::availability().reason);
    if (which == JAGE_SHARE_TEXT_ALBUM_REASON) return out.copy(sh::availability().album_reason);
    if (which == JAGE_SHARE_TEXT_ALBUM_SKIPPED) return out.copy(held().album_skipped);
    return 0;
}

std::int32_t share_save(const char* path, std::uint32_t path_length, const char* name, std::uint32_t name_length, std::uint64_t* id) {
    sh::GalleryItem item;
    item.path = view(path, path_length);
    item.name = view(name, name_length);
    sh::RequestId got = 0;
    const sh::Status s = sh::save_to_gallery(item, &got);
    if (id != nullptr) *id = got;
    return static_cast<std::int32_t>(s);
}

std::int32_t share_save_album(const char* path, std::uint32_t path_length, const char* name, std::uint32_t name_length, const char* album, std::uint32_t album_length,
                              std::uint64_t* id) {
    sh::GalleryItem item;
    item.path = view(path, path_length);
    item.name = view(name, name_length);
    item.album = std::string(view(album, album_length));
    sh::RequestId got = 0;
    const sh::Status s = sh::save_to_gallery(item, &got);
    if (id != nullptr) *id = got;
    return static_cast<std::int32_t>(s);
}

std::int32_t share_open(const char* subject, std::uint32_t subject_length, const char* text, std::uint32_t text_length, const char* files, std::uint32_t files_length,
                        std::uint64_t* id) {
    sh::Sheet sheet;
    sheet.subject = view(subject, subject_length);
    sheet.text = view(text, text_length);
    const std::string_view list = view(files, files_length);
    for (std::size_t at = 0; at < list.size();) {
        const std::size_t end = std::min(list.find('\n', at), list.size());
        if (end > at) sheet.files.emplace_back(list.substr(at, end - at));
        at = end + 1;
    }
    sh::RequestId got = 0;
    const sh::Status s = sh::open_sheet(sheet, &got);
    if (id != nullptr) *id = got;
    return static_cast<std::int32_t>(s);
}

std::uint32_t share_event(std::uint64_t* id, std::uint32_t* outcome, char* detail, std::uint32_t capacity) {
    Held& h = held();
    if (!h.held && !sh::poll(h.event)) return 0;
    h.held = true;
    const sh::Event& e = h.event;
    if (id != nullptr) *id = e.id;
    if (outcome != nullptr) *outcome = static_cast<std::uint32_t>(e.outcome);
    const auto need = static_cast<std::uint32_t>(e.detail.size());
    if (need > 0 && (detail == nullptr || capacity < need)) return need + 1;
    if (need > 0) std::memcpy(detail, e.detail.data(), need);
    h.held = false;
    h.album_skipped = e.album_skipped;
    return need + 1;
}

std::int32_t share_null(std::uint32_t op, std::uint32_t arg, const char* text, std::uint32_t length) {
    namespace nb = sh::null_backend;
    const auto outcome = [](std::uint32_t v) { return v <= JAGE_SHARE_FAILED ? static_cast<sh::Outcome>(v) : sh::Outcome::Failed; };
    static nb::Config last;  // the configuration ALBUM_SKIP amends
    switch (op) {
    case JAGE_SHARE_NULL_CONFIGURE: {
        nb::Config& c = last;
        c = nb::Config{};
        c.gallery = (arg & JAGE_SHARE_NULL_GALLERY) != 0;
        c.sheet = (arg & JAGE_SHARE_NULL_SHEET) != 0;
        c.hold = (arg & JAGE_SHARE_NULL_HOLD) != 0;
        c.album = (arg & JAGE_SHARE_NULL_ALBUM) != 0;
        c.save = outcome((arg >> 8) & 0xFF);
        c.share = outcome((arg >> 16) & 0xFF);
        c.reason = view(text, length);
        nb::configure(c);
        return 1;
    }
    case JAGE_SHARE_NULL_COMPLETE: return nb::complete(outcome(arg), view(text, length)) ? 1 : 0;
    case JAGE_SHARE_NULL_ALBUM_SKIP:
        last.album_skip = view(text, length);
        nb::configure(last);
        return 1;
    default: return 0;
    }
}

}  // namespace

void fill_share_rows(JageApi& t) {
    t.share_select = &share_select;
    t.share_state = &share_state;
    t.share_text_snapshot = &share_text_snapshot;
    t.share_save = &share_save;
    t.share_open = &share_open;
    t.share_event = &share_event;
    t.share_null = &share_null;
    t.share_save_album = &share_save_album;
}

}  // namespace jage::scripting
