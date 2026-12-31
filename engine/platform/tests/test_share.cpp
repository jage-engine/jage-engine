// The gallery and share sheet interface (manual 04, "Gallery and share sheet"): the checks, the one open request, the null backend, a desktop's stated refusal.
#include <string>
#include <vector>

#include "jage/platform/application.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/share.hpp"
#include "jage/platform/share_backend.hpp"
#include "jage/test/test.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace {

namespace p = jage::platform;
namespace sh = jage::platform::share;
namespace nb = jage::platform::share::null_backend;

bool has(const std::string& text, std::string_view part) { return text.find(part) != std::string::npos; }

std::vector<sh::Event> drain() {
    std::vector<sh::Event> out;
    sh::Event e;
    while (sh::poll(e)) out.push_back(e);
    return out;
}

}  // namespace

// Acceptance: what the gallery and the sheet take is checked before any backend sees it, with the reason.
JAGE_TEST(share, requests_are_checked_with_the_reason_before_a_backend_sees_them) {
    const jage::test::TempDir tmp("share-checks");
    const std::string photo = tmp.child("frame.PNG"), clip = tmp.child("run.mp4"), notes = tmp.child("notes.txt");
    JAGE_CHECK(p::write_text(photo, "png") && p::write_text(clip, "mp4") && p::write_text(notes, "text"));
    JAGE_CHECK(sh::mime_type(photo) == "image/png" && sh::mime_type("a.jpeg") == "image/jpeg" && sh::mime_type(clip) == "video/mp4" && sh::mime_type("a.mov") == "video/quicktime" &&
               sh::mime_type(notes) == "text/plain" && sh::mime_type("a.bin") == "application/octet-stream" && sh::mime_type("noext") == "application/octet-stream");
    std::string path, name, error;
    sh::Media media = sh::Media::Video;
    JAGE_CHECK(sh::check_item({photo, ""}, path, name, media, error) == sh::Status::Ok && path == photo && name == "frame.PNG" && media == sh::Media::Image);
    JAGE_CHECK(sh::check_item({clip, "Lap 3"}, path, name, media, error) == sh::Status::Ok && name == "Lap 3.mp4" && media == sh::Media::Video);
    JAGE_CHECK(sh::check_item({photo, "card.jpg"}, path, name, media, error) == sh::Status::InvalidRequest && has(error, "another file type"));
    JAGE_CHECK(sh::check_item({photo, "a/b.png"}, path, name, media, error) == sh::Status::InvalidRequest && has(error, "folder separator"));
    JAGE_CHECK(sh::check_item({photo, ".png"}, path, name, media, error) == sh::Status::InvalidRequest && has(error, "starts with a dot"));
    JAGE_CHECK(sh::check_item({notes, ""}, path, name, media, error) == sh::Status::InvalidRequest && has(error, "PNG or JPEG images and MP4 or MOV videos"));
    JAGE_CHECK(sh::check_item({tmp.child("gone.png"), ""}, path, name, media, error) == sh::Status::NoFile && has(error, "no file at"));
    JAGE_CHECK(sh::check_item({"../up.png", ""}, path, name, media, error) == sh::Status::InvalidRequest);
    JAGE_CHECK(sh::check_item({"photos/none.png", ""}, path, name, media, error) == sh::Status::NoFile && has(error, p::join(p::shared_data_path(), "photos/none.png")));
    std::vector<std::string> paths;
    JAGE_CHECK(sh::check_sheet({"", "", {}}, paths, error) == sh::Status::InvalidRequest && has(error, "neither text nor a file"));
    JAGE_CHECK(sh::check_sheet({"Subject", "", {photo, notes}}, paths, error) == sh::Status::Ok && paths == (std::vector<std::string>{photo, notes}));
    JAGE_CHECK(sh::check_sheet({"", "x", std::vector<std::string>(sh::kMaxFiles + 1, photo)}, paths, error) == sh::Status::InvalidRequest && has(error, "at most 8 files"));
    JAGE_CHECK(sh::check_sheet({std::string(sh::kMaxSubjectBytes + 1, 's'), "x", {}}, paths, error) == sh::Status::InvalidRequest && has(error, "subject"));
    JAGE_CHECK(sh::check_sheet({"", "x", {tmp.child("gone.png")}}, paths, error) == sh::Status::NoFile);
}

// Acceptance: one request open at a time, each accepted one ends with exactly one outcome, a refused one with none; the null backend gets
// the resolved request; a backend change ends the open request with Failed.
JAGE_TEST(share, one_open_request_ends_with_exactly_one_outcome_on_the_null_backend) {
    const jage::test::TempDir tmp("share-null");
    const std::string photo = tmp.child("frame.png"), notes = tmp.child("notes.txt");
    JAGE_CHECK(p::write_text(photo, "png") && p::write_text(notes, "text"));
    sh::select(sh::Backend::Null);
    nb::configure({});
    const sh::Availability a = sh::availability();
    JAGE_CHECK(a.backend == "null" && a.gallery && a.sheet);
    sh::RequestId first = 0, second = 0;
    JAGE_CHECK(sh::save_to_gallery({photo, "card"}, &first) == sh::Status::Ok && first != 0 && sh::busy());
    JAGE_CHECK(sh::open_sheet({"", "x", {}}, &second) == sh::Status::Busy && second == 0);
    std::vector<sh::Event> got = drain();
    JAGE_CHECK(got.size() == 1 && got[0].id == first && got[0].outcome == sh::Outcome::Saved && got[0].detail == "null:" + std::to_string(first) && !sh::busy());
    nb::Received r = nb::received();
    JAGE_CHECK(r.saves == 1 && r.path == photo && r.name == "card.png" && r.mime == "image/png" && r.media == sh::Media::Image);

    nb::Config held;
    held.hold = true;
    nb::configure(held);
    JAGE_CHECK(sh::open_sheet({"Scratch card", "I won!", {photo, notes}}, &second) == sh::Status::Ok && second > first);
    JAGE_CHECK(drain().empty() && sh::busy() && sh::save_to_gallery({photo, ""}) == sh::Status::Busy);
    r = nb::received();
    JAGE_CHECK(r.sheets == 1 && r.subject == "Scratch card" && r.text == "I won!" && r.files == (std::vector<std::string>{photo, notes}) &&
               r.mimes == (std::vector<std::string>{"image/png", "text/plain"}));
    JAGE_CHECK(nb::complete(sh::Outcome::Dismissed, "") && !nb::complete(sh::Outcome::Shared, ""));
    got = drain();
    JAGE_CHECK(got.size() == 1 && got[0].id == second && got[0].outcome == sh::Outcome::Dismissed && !sh::busy());

    sh::report(second, sh::Outcome::Shared, "late");
    JAGE_CHECK(drain().empty());
    sh::RequestId third = 0;
    JAGE_CHECK(sh::save_to_gallery({photo, ""}, &third) == sh::Status::Ok);
    sh::select(sh::Backend::System);
    JAGE_CHECK(nb::complete(sh::Outcome::Saved, ""));
    got = drain();
    JAGE_CHECK(got.size() == 1 && got[0].id == third && got[0].outcome == sh::Outcome::Failed && has(got[0].detail, "backend changed"));

    sh::select(sh::Backend::Null);
    nb::Config denied;
    denied.save = sh::Outcome::Denied;
    denied.detail = "the user refused";
    nb::configure(denied);
    JAGE_CHECK(sh::save_to_gallery({photo, ""}) == sh::Status::Ok);
    got = drain();
    JAGE_CHECK(got.size() == 1 && got[0].outcome == sh::Outcome::Denied && got[0].detail == "the user refused");
    nb::Config none;
    none.gallery = false;
    none.reason = "no gallery here";
    nb::configure(none);
    JAGE_CHECK(sh::save_to_gallery({photo, ""}) == sh::Status::NotSupported && !sh::busy() && drain().empty() && sh::availability().reason == "no gallery here");
    JAGE_CHECK(sh::open_sheet({"", "x", {}}) == sh::Status::Ok && drain().size() == 1);
    nb::configure({});
    sh::select(sh::Backend::System);
}

// Acceptance: an album names one folder (non-empty, at most kMaxAlbumBytes, no separator); none keeps the top level; a backend without
// albums refuses one with its reason; a save that went in without its album says why.
JAGE_TEST(share, an_album_is_one_checked_folder_name_and_none_keeps_the_top_level) {
    const jage::test::TempDir tmp("share-album");
    const std::string photo = tmp.child("frame.png");
    JAGE_CHECK(p::write_text(photo, "png"));
    std::string error;
    JAGE_CHECK(sh::check_album("Rainbow Scratch", error) == sh::Status::Ok && sh::check_album(std::string(sh::kMaxAlbumBytes, 'a'), error) == sh::Status::Ok);
    JAGE_CHECK(sh::check_album("", error) == sh::Status::InvalidRequest && has(error, "the album is empty"));
    JAGE_CHECK(sh::check_album(std::string(sh::kMaxAlbumBytes + 1, 'a'), error) == sh::Status::InvalidRequest && has(error, "longer than 100 bytes"));
    for (const char* bad : {"a/b", "a\\b", "a:b", "a*b", "a?b", "a\"b", "a<b", "a>b", "a|b", "a\tb"})
        JAGE_CHECK(sh::check_album(bad, error) == sh::Status::InvalidRequest && has(error, "folder separator"));
    for (const char* bad : {".hidden", "..", " lead", "trail ", "end."}) JAGE_CHECK(sh::check_album(bad, error) == sh::Status::InvalidRequest && has(error, "starts with a dot"));
    std::string path, name;
    sh::Media media = sh::Media::Video;
    JAGE_CHECK(sh::check_item({photo, "", "../up"}, path, name, media, error) == sh::Status::InvalidRequest && has(error, "folder separator"));
    JAGE_CHECK(sh::check_item({photo, "", std::string()}, path, name, media, error) == sh::Status::InvalidRequest && has(error, "the album is empty"));

    sh::select(sh::Backend::Null);
    nb::configure({});
    const sh::Availability a = sh::availability();
    JAGE_CHECK(a.album && a.album_reason.empty());
    sh::RequestId id = 0;
    JAGE_CHECK(sh::save_to_gallery({photo, "card"}, &id) == sh::Status::Ok);
    std::vector<sh::Event> got = drain();
    JAGE_CHECK(got.size() == 1 && got[0].outcome == sh::Outcome::Saved && got[0].album_skipped.empty() && nb::received().album.empty());
    JAGE_CHECK(sh::save_to_gallery({photo, "card", "Rainbow Scratch"}, &id) == sh::Status::Ok);
    got = drain();
    JAGE_CHECK(got.size() == 1 && got[0].id == id && got[0].outcome == sh::Outcome::Saved && got[0].album_skipped.empty() && nb::received().album == "Rainbow Scratch");
    JAGE_CHECK(sh::save_to_gallery({photo, "card", "a/b"}, &id) == sh::Status::InvalidRequest && id == 0 && !sh::busy());

    nb::Config skip;
    skip.album_skip = "no read-write access";
    nb::configure(skip);
    JAGE_CHECK(sh::save_to_gallery({photo, "", "Rainbow Scratch"}) == sh::Status::Ok);
    got = drain();
    JAGE_CHECK(got.size() == 1 && got[0].outcome == sh::Outcome::Saved && got[0].album_skipped == "no read-write access");
    JAGE_CHECK(sh::save_to_gallery({photo, ""}) == sh::Status::Ok);
    got = drain();
    JAGE_CHECK(got.size() == 1 && got[0].album_skipped.empty() && nb::received().album.empty());

    nb::Config flat;
    flat.album = false;
    flat.reason = "no albums here";
    nb::configure(flat);
    const sh::Availability b = sh::availability();
    JAGE_CHECK(b.gallery && !b.album && b.album_reason == "no albums here");
    JAGE_CHECK(sh::save_to_gallery({photo, "", "Rainbow Scratch"}, &id) == sh::Status::NotSupported && id == 0 && !sh::busy() && drain().empty());
    JAGE_CHECK(sh::save_to_gallery({photo, ""}) == sh::Status::Ok && drain().size() == 1);
    nb::configure({});
    sh::select(sh::Backend::System);
}

// Acceptance: a build without a backend of its own (the desktops) answers NotSupported with a stated reason and opens nothing.
JAGE_TEST(share, a_build_without_a_backend_states_why_and_opens_nothing) {
#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IOS)
    JAGE_CHECK(sh::availability().backend != "none");
#else
    const jage::test::TempDir tmp("share-none");
    const std::string photo = tmp.child("frame.png");
    JAGE_CHECK(p::write_text(photo, "png"));
    sh::select(sh::Backend::System);
    const sh::Availability a = sh::availability();
    JAGE_CHECK(a.backend == "none" && !a.gallery && !a.sheet && !a.album && (has(a.reason, "Android and iOS only") || has(a.reason, "carries no photo gallery")));
    sh::RequestId id = 7;
    JAGE_CHECK(sh::save_to_gallery({photo, ""}, &id) == sh::Status::NotSupported && id == 0);
    JAGE_CHECK(sh::open_sheet({"s", "t", {photo}}, &id) == sh::Status::NotSupported && id == 0 && !sh::busy() && drain().empty());
    JAGE_CHECK(sh::save_to_gallery({tmp.child("gone.png"), ""}) == sh::Status::NoFile);
#endif
}
