// Paths below a root: the lexical rules L1 to L9 by string in both forms, the classes L10 and L11, the on-disk rules F1 to F15 in a temp root.
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/platform/file.hpp"
#include "jage/platform/mount_preview.hpp"
#include "jage/platform/resolved_root.hpp"
#include "jage/test/test.hpp"

#include "held_privilege.hpp"

namespace p = jage::platform;

namespace {

constexpr p::PathForm kPosix = p::PathForm::Posix;
constexpr p::PathForm kWindows = p::PathForm::Windows;

bool folds(std::string_view relative, std::string_view expected, p::PathForm form, p::FolderItself itself = p::FolderItself::Refused) {
    std::string folded, error;
    return p::fold_relative(relative, folded, error, itself, form) && folded == expected && error.empty();
}

bool refused(std::string_view relative, p::PathForm form, std::string_view says = {}) {
    std::string folded, error;
    return !p::fold_relative(relative, folded, error, p::FolderItself::Refused, form) && folded.empty() && error.find("path \"") == 0 &&
           (says.empty() || error.find(says) != std::string::npos);
}

std::string make_root(const jage::test::TempDir& dir) {
    JAGE_CHECK(p::create_directories(dir.child("root")));
    const std::string root = p::resolved_path(dir.child("root"));
    JAGE_CHECK(!root.empty());
    return root;
}

bool inside(std::string_view root, std::string_view relative, std::string* full_out = nullptr) {
    std::string full, error;
    const bool ok = p::path_inside(root, relative, full, error);
    if (full_out != nullptr) *full_out = full;
    return ok && error.empty() && full == p::join(root, p::normalize(relative));
}

bool outside(std::string_view root, std::string_view relative, std::string_view says) {
    std::string full, error;
    return !p::path_inside(root, relative, full, error) && full.empty() && error.find(says) != std::string::npos;
}

bool hard_link(const std::string& existing, const std::string& link) {
#if defined(_WIN32)
    const std::wstring e(existing.begin(), existing.end()), l(link.begin(), link.end());
    return ::CreateHardLinkW(l.c_str(), e.c_str(), nullptr) != 0;
#else
    return ::link(existing.c_str(), link.c_str()) == 0;
#endif
}

struct EmptyTree final : p::MountedTree {
    bool read(std::string_view, std::vector<std::uint8_t>&) const override { return false; }
    bool stat(std::string_view, p::FileInfo&) const override { return false; }
    bool list(std::string_view, std::vector<p::FileInfo>&) const override { return false; }
};

}  // namespace

JAGE_TEST(path, a_release_preview_is_private_and_respects_deeper_mounts_and_base_reads) {
    constexpr std::string_view root = "preview:/project";
    const auto live = std::make_shared<EmptyTree>();
    const auto staged = std::make_shared<EmptyTree>();
    const auto child = std::make_shared<EmptyTree>();
    p::mount(root, live);
    p::mount("preview:/project/child", child);
    {
        p::detail::MountPreview scope(root, staged);
        JAGE_CHECK(p::detail::mounted("preview:/project/index").tree == staged);
        JAGE_CHECK(p::detail::mounted("preview:/project/child/file").tree == child);
        JAGE_CHECK(!p::detail::mounted_beneath("preview:/project/index", root));
        bool unchanged = false;
        std::thread other([&] { unchanged = p::detail::mounted("preview:/project/index").tree == live; });
        other.join();
        JAGE_CHECK(unchanged);
    }
    JAGE_CHECK(p::detail::mounted("preview:/project/index").tree == live);
    p::unmount("preview:/project/child");
    p::unmount(root);
}

JAGE_TEST(path, l1_relative_paths_fold_and_posix_names_with_colons_device_words_and_backslashes_stay_names) {
    for (const p::PathForm form : {kPosix, kWindows}) {
        JAGE_CHECK(folds("a/b", "a/b", form));
        JAGE_CHECK(folds("./a//b/", "a/b", form));
        JAGE_CHECK(folds("a/../b", "b", form));
    }
    JAGE_CHECK(folds("a:b.wav", "a:b.wav", kPosix));
    JAGE_CHECK(folds("aux.png", "aux.png", kPosix));
    JAGE_CHECK(folds("Ship .png", "Ship .png", kPosix));
    JAGE_CHECK(folds("a\\b", "a\\b", kPosix));
    JAGE_CHECK(folds("a\\b", "a/b", kWindows));
}

JAGE_TEST(path, l2_the_root_folder_itself_is_refused_unless_allowed) {
    for (const p::PathForm form : {kPosix, kWindows}) {
        for (const std::string_view itself : {"", ".", "a/..", "./"}) {
            JAGE_CHECK(refused(itself, form, "names the root folder itself"));
            JAGE_CHECK(folds(itself, "", form, p::FolderItself::Allowed));
        }
    }
}

JAGE_TEST(path, l3_a_dot_dot_with_nothing_left_to_fold_against_climbs_out) {
    for (const p::PathForm form : {kPosix, kWindows}) {
        for (const std::string_view climb : {"..", "../x", "a/../../x", "../root/x", "a/b/../../.."})
            JAGE_CHECK(refused(climb, form, "climbs out of its root"));
    }
    JAGE_CHECK(refused("a\\..\\..\\x", kWindows, "climbs out"));
    JAGE_CHECK(folds("a\\..\\..\\x", "a\\..\\..\\x", kPosix));
}

JAGE_TEST(path, l4_absolute_paths_are_refused_in_every_spelling_of_their_form) {
    for (const p::PathForm form : {kPosix, kWindows}) {
        JAGE_CHECK(refused("/etc/x", form, "is absolute"));
        JAGE_CHECK(refused("//server/x", form, "is absolute"));
    }
    for (const std::string_view w : {"\\x", "\\\\server\\share\\x", "\\\\?\\C:\\x", "\\\\?\\UNC\\s\\x", "\\\\.\\pipe\\x", "C:\\x", "C:/x", "c:x"})
        JAGE_CHECK(refused(w, kWindows, "is absolute"));
    JAGE_CHECK(folds("\\x", "\\x", kPosix));
    JAGE_CHECK(folds("C:/x", "C:/x", kPosix));
}

JAGE_TEST(path, l5_rule_w_refuses_streams_devices_trailing_dots_and_spaces_and_bad_utf8_under_the_windows_form_only) {
    struct Case { std::string_view path, says; };
    for (const Case c : {Case{"a/name:stream", "drive or a stream"}, Case{"x:y.wav", "is absolute"}, Case{"aux.png", "as a device"},
                         Case{"d/AUX", "as a device"}, Case{"con .txt", "as a device"}, Case{"COM1.log", "as a device"}, Case{"com0", "as a device"},
                         Case{"lpt\xC2\xB9.txt", "as a device"}, Case{"COM\xC2\xB3", "as a device"}, Case{"CONIN$", "as a device"},
                         Case{"conout$.x", "as a device"}, Case{"nul", "as a device"}, Case{"prn.a.b", "as a device"}, Case{"a.", "a dot or a space"},
                         Case{"a /b", "a dot or a space"}, Case{"...", "a dot or a space"}, Case{"a/\xFF.png", "not UTF-8"},
                         Case{"\xC0\xAF", "not UTF-8"}, Case{"\xED\xA0\x80", "not UTF-8"}, Case{"\xE2\x82", "not UTF-8"}}) {
        JAGE_CHECK(refused(c.path, kWindows, c.says));
        JAGE_CHECK(folds(c.path, c.path, kPosix));
    }
    for (const std::string_view ordinary : {"COM10", "auxiliary.png", "console.txt", "LPT", "a.b", "\xC3\xA4.png", "\xF0\x9F\x8E\xAE"})
        JAGE_CHECK(folds(ordinary, ordinary, kWindows));
}

JAGE_TEST(path, l9_the_windows_form_refuses_wildcards_quotes_angles_pipes_and_control_bytes_and_posix_keeps_them_as_names) {
    for (const std::string_view name : {"a*.png", "what?", "say\"hi\"", "a<b", "a>b", "a|b", "d/x*y/z", "tab\x01", "end\x1f"}) {
        std::string folded, error;
        p::PathRefusal why = p::PathRefusal::None;
        JAGE_CHECK(!p::fold_relative(name, folded, error, p::FolderItself::Refused, kWindows, why) && why == p::PathRefusal::WindowsName &&
                   error.find("cannot exist on Windows") != std::string::npos);
        JAGE_CHECK(folds(name, name, kPosix));
    }
    for (const std::string_view name : {"a\x7f", "a b", "d/a b.png"}) JAGE_CHECK(folds(name, name, kWindows));
}

JAGE_TEST(path, l10_each_refusal_names_its_class_by_cause) {
    struct Case { std::string_view path; p::PathForm form; p::PathRefusal why; };
    const std::string with_nul("a\0b", 3);
    for (const Case c : {Case{with_nul, kPosix, p::PathRefusal::Nul}, Case{"..", kPosix, p::PathRefusal::Climbs}, Case{"/etc/x", kPosix, p::PathRefusal::Climbs},
                         Case{"C:\\x", kWindows, p::PathRefusal::Climbs}, Case{"a/..", kPosix, p::PathRefusal::FolderItself},
                         Case{"aux.png", kWindows, p::PathRefusal::WindowsName}, Case{"d/a:b", kWindows, p::PathRefusal::WindowsName}, Case{"a/b", kPosix, p::PathRefusal::None}}) {
        std::string folded, error;
        p::PathRefusal why = p::PathRefusal::Leaves;
        (void)p::fold_relative(c.path, folded, error, p::FolderItself::Refused, c.form, why);
        JAGE_CHECK(why == c.why);
    }
    const jage::test::TempDir dir("path-l10");
    const std::string root = make_root(dir);
    const std::string away = dir.child("away");
    JAGE_CHECK(p::create_directories(away) && p::create_directory_link(away, p::join(root, "out")));
    const auto why_of = [](std::string_view r, std::string_view rel) {
        std::string full, error;
        p::PathRefusal why = p::PathRefusal::None;
        (void)p::path_inside(r, rel, full, error, p::FolderItself::Refused, why);
        return why;
    };
    JAGE_CHECK(why_of(root, "out/x") == p::PathRefusal::Leaves && why_of(root, "in/x") == p::PathRefusal::None);
    JAGE_CHECK(why_of(root, "../x") == p::PathRefusal::Climbs && why_of(root, "a/..") == p::PathRefusal::FolderItself);
    JAGE_CHECK(p::create_directory_link(dir.child("gone"), p::join(root, "dangling")) && why_of(root, "dangling/x") == p::PathRefusal::Leaves);
    JAGE_CHECK(why_of("", "x") == p::PathRefusal::RootMissing && why_of(dir.child("none"), "x") == p::PathRefusal::RootMissing);
#if !defined(_WIN32)
    if (::geteuid() == 0) {
        std::printf("skipped: the superuser reads a folder of mode 0, so the unexaminable part is not checked\n");
    } else {
        JAGE_CHECK(p::create_directories(p::join(root, "shut/inner")) && ::chmod(p::join(root, "shut").c_str(), 0) == 0);
        const p::PathRefusal shut = why_of(root, "shut/inner/x");
        JAGE_CHECK(::chmod(p::join(root, "shut").c_str(), 0700) == 0);
        JAGE_CHECK(shut == p::PathRefusal::Unexaminable);
    }
#endif
    // the held spelling became a link elsewhere: every refusal below it is the root's
    const std::string moved = dir.child("moved");
    JAGE_CHECK(p::rename(root, moved) && p::create_directory_link(moved, root));
    JAGE_CHECK(why_of(root, "in/x") == p::PathRefusal::RootUnresolved && why_of(root, "out/x") == p::PathRefusal::RootUnresolved);
}

JAGE_TEST(path, l11_a_name_the_system_cannot_hold_is_invalid_on_windows_and_missing_elsewhere) {
    const jage::test::TempDir dir("path-l11");
    const std::string root = make_root(dir);
    const auto why_of = [](std::string_view r, std::string_view rel) {
        std::string full, error;
        p::PathRefusal why = p::PathRefusal::None;
        (void)p::path_inside(r, rel, full, error, p::FolderItself::Refused, why);
        return why;
    };
    std::string resolved;
#if defined(_WIN32)
    JAGE_CHECK(p::detail::entry_kind(p::join(root, "a*b")) == p::detail::EntryKind::Invalid);
    JAGE_CHECK(why_of(p::join(root, "a*b"), "x") == p::PathRefusal::RootUnresolved);
    JAGE_CHECK(p::detail::resolve_root(p::join(root, "a*b"), resolved) == p::detail::RootResolve::Unresolvable);
    JAGE_CHECK(why_of(root, std::string(256, 'a')) == p::PathRefusal::WindowsName);
#else
    JAGE_CHECK(p::detail::entry_kind(p::join(root, "a*b")) == p::detail::EntryKind::Missing);
    JAGE_CHECK(why_of(p::join(root, "a*b"), "x") == p::PathRefusal::RootMissing);
    JAGE_CHECK(p::detail::resolve_root(p::join(root, "a*b"), resolved) == p::detail::RootResolve::Missing);
#endif
}

// A resolved root resolves on first use, and again once only for a refusal of the root itself: missing or no longer itself.
JAGE_TEST(path, a_resolved_root_retries_once_for_the_root_classes_and_never_for_a_link_out_below_it) {
    const jage::test::TempDir dir("path-retry");
    JAGE_CHECK(p::create_directories(dir.child("a")) && p::create_directories(dir.child("b")) && p::create_directories(dir.child("away")));
    const std::string link = dir.child("project");
    JAGE_CHECK(p::create_directory_link(dir.child("a"), link));
    const p::ResolvedRoot root(link);
    JAGE_CHECK(root.resolves() == 0 && root.state() == p::RootState::Unresolved);
    std::string full, error;
    p::PathRefusal why = p::PathRefusal::Leaves;
    JAGE_CHECK(root.inside("x.txt", full, error, p::FolderItself::Refused, &why) && why == p::PathRefusal::None && root.resolves() == 1);
    JAGE_CHECK(full == p::join(p::resolved_path(dir.child("a")), "x.txt"));
    // the folder held is gone and the link points elsewhere: RootMissing, one resolve, the retry lands in the new folder
    JAGE_CHECK(p::rename(dir.child("a"), dir.child("a-old")) && p::remove_link(link) && p::create_directory_link(dir.child("b"), link));
    JAGE_CHECK(root.inside("x.txt", full, error) && full == p::join(p::resolved_path(dir.child("b")), "x.txt") && root.resolves() == 2);
    // the folder held became a link itself: RootUnresolved, one resolve, the retry follows it
    JAGE_CHECK(p::rename(dir.child("b"), dir.child("b2")) && p::create_directory_link(dir.child("b2"), dir.child("b")));
    JAGE_CHECK(root.inside("y.txt", full, error) && full == p::join(p::resolved_path(dir.child("b2")), "y.txt") && root.resolves() == 3);
    // a link below the root that leads out is final: no resolve
    JAGE_CHECK(p::create_directory_link(dir.child("away"), p::join(dir.child("b2"), "out")));
    JAGE_CHECK(!root.inside("out/z.txt", full, error, p::FolderItself::Refused, &why) && why == p::PathRefusal::Leaves && full.empty() && root.resolves() == 3);
    JAGE_CHECK(!root.inside("../z.txt", full, error, p::FolderItself::Refused, &why) && why == p::PathRefusal::Climbs && root.resolves() == 3);
}

JAGE_TEST(path, a_resolved_root_that_is_missing_or_empty_refuses_with_the_root_class_and_resolves_when_it_appears) {
    const jage::test::TempDir dir("path-missing-root");
    std::string full, error;
    p::PathRefusal why = p::PathRefusal::None;
    const p::ResolvedRoot none("");
    JAGE_CHECK(!none.inside("x", full, error, p::FolderItself::Refused, &why) && why == p::PathRefusal::RootMissing && none.state() == p::RootState::Missing && none.resolves() == 0);
    const p::ResolvedRoot later(dir.child("later"));
    JAGE_CHECK(!later.inside("x", full, error, p::FolderItself::Refused, &why) && why == p::PathRefusal::RootMissing && later.resolves() == 1);
    JAGE_CHECK(!later.inside("../x", full, error, p::FolderItself::Refused, &why) && why == p::PathRefusal::Climbs);
    JAGE_CHECK(p::create_directories(dir.child("later")));
    JAGE_CHECK(later.inside("x", full, error) && later.state() == p::RootState::Resolved);
    // a child root takes its spelling from its parent's resolved one at each resolve
    const auto parent = std::make_shared<const p::ResolvedRoot>(dir.child("later"));
    const p::ResolvedRoot cache(parent, "cache");
    JAGE_CHECK(!cache.inside("j.log", full, error, p::FolderItself::Refused, &why) && why == p::PathRefusal::RootMissing);
    JAGE_CHECK(p::create_directories(dir.child("later/cache")) && cache.inside("j.log", full, error) && full == p::join(p::resolved_path(dir.child("later/cache")), "j.log"));
    JAGE_CHECK(cache.within(*parent) && !parent->within(cache));
}

// below() takes a folder the root gave out in either spelling, checks the child there, and refuses a folder elsewhere; checked_child joins without a root.
JAGE_TEST(path, below_checks_a_child_of_a_folder_the_root_gave_out_and_checked_child_joins_without_a_root) {
    const jage::test::TempDir dir("path-below");
    JAGE_CHECK(p::create_directories(dir.child("real/sub")) && p::create_directories(dir.child("real/other")) && p::create_directories(dir.child("away")));
    JAGE_CHECK(p::create_directory_link(dir.child("real"), dir.child("project")));
    const p::ResolvedRoot root(dir.child("project"));
    const std::string resolved = p::resolved_path(dir.child("real"));
    std::string relative, full, error;
    p::PathRefusal why = p::PathRefusal::None;
    // the resolved spelling and the given one (through the link) both name the same folder
    JAGE_CHECK(root.relative_of(p::join(resolved, "sub"), relative, error) && relative == "sub");
    JAGE_CHECK(root.relative_of(dir.child("project/sub"), relative, error) && relative == "sub");
    JAGE_CHECK(root.relative_of(dir.child("project"), relative, error) && relative.empty());
    JAGE_CHECK(!root.relative_of(dir.child("away"), relative, error) && error.find("does not lie below its root") != std::string::npos);
    JAGE_CHECK(root.below(dir.child("project/sub"), "f.txt", full, error) && full == p::join(resolved, "sub/f.txt"));
    JAGE_CHECK(root.below(p::join(resolved, "sub"), "f.txt", full, error) && full == p::join(resolved, "sub/f.txt"));
    JAGE_CHECK(!root.below(dir.child("away"), "f.txt", full, error, &why) && why == p::PathRefusal::Leaves && full.empty());
    // a child that links out, one that links in, and .. as the child
    JAGE_CHECK(p::create_directory_link(dir.child("away"), dir.child("real/sub/out")) && p::create_directory_link(dir.child("real/other"), dir.child("real/sub/in")));
    JAGE_CHECK(!root.below(dir.child("project/sub"), "out", full, error, &why) && why == p::PathRefusal::Leaves && error.find("outside its root") != std::string::npos);
    JAGE_CHECK(root.below(dir.child("project/sub"), "in", full, error, &why) && why == p::PathRefusal::None && full == p::join(resolved, "sub/in"));
    JAGE_CHECK(root.below(dir.child("project/sub"), "../other", full, error) && full == p::join(resolved, "other"));
    JAGE_CHECK(!root.below(dir.child("project/sub"), "..", full, error, &why) && why == p::PathRefusal::FolderItself);
    JAGE_CHECK(!root.below(dir.child("project"), "..", full, error, &why) && why == p::PathRefusal::Climbs);
    // checked_child: through the root when one is given, a plain join when none is
    JAGE_CHECK(p::checked_child(&root, dir.child("project/sub"), "in", full, error) && full == p::join(resolved, "sub/in"));
    JAGE_CHECK(!p::checked_child(&root, dir.child("project/sub"), "out", full, error));
    JAGE_CHECK(p::checked_child(nullptr, dir.child("away"), "x.txt", full, error) && full == p::join(dir.child("away"), "x.txt"));
}

JAGE_TEST(path, l6_a_nul_byte_is_refused_in_both_forms) {
    const std::string with_nul("a\0b", 3);
    for (const p::PathForm form : {kPosix, kWindows}) JAGE_CHECK(refused(with_nul, form, "holds a NUL byte"));
    std::string full, error;
    JAGE_CHECK(!p::path_inside("/", with_nul, full, error) && error.find("a\\x00b") != std::string::npos);
}

JAGE_TEST(path, l7_is_absolute_answers_per_form) {
    JAGE_CHECK(p::is_absolute("/x", kPosix) && p::is_absolute("/x", kWindows));
    JAGE_CHECK(!p::is_absolute("\\x", kPosix) && p::is_absolute("\\x", kWindows));
    JAGE_CHECK(!p::is_absolute("C:x", kPosix) && p::is_absolute("C:x", kWindows) && p::is_absolute("z:\\x", kWindows));
    JAGE_CHECK(!p::is_absolute("", kPosix) && !p::is_absolute("", kWindows) && !p::is_absolute("a/b", kWindows) && !p::is_absolute("1:x", kWindows));
    JAGE_CHECK(p::is_absolute("/x") && (p::host_path_form() == kWindows) == p::is_absolute("\\x"));
}

JAGE_TEST(path, l8_the_error_names_the_path_with_control_bytes_escaped) {
    std::string folded, error;
    JAGE_CHECK(!p::fold_relative("../\x1b[31mred\x7f", folded, error, p::FolderItself::Refused, kPosix));
    JAGE_CHECK(error == "path \"../\\x1b[31mred\\x7f\" climbs out of its root with \"..\"");
    JAGE_CHECK(error.find('\x1b') == std::string::npos && error.find('\x7f') == std::string::npos);
}

JAGE_TEST(path, f1_a_missing_file_below_the_root_is_accepted) {
    const jage::test::TempDir dir("path-f1");
    const std::string root = make_root(dir);
    JAGE_CHECK(p::create_directories(p::join(root, "a")));
    JAGE_CHECK(inside(root, "new.txt") && inside(root, "a/b/c/new.txt") && inside(root, "a"));
    std::string full;
    JAGE_CHECK(inside(root, "a/./x/../new.txt", &full) && full == p::join(root, "a/new.txt"));
}

JAGE_TEST(path, f2_a_link_inside_to_inside_is_accepted) {
    const jage::test::TempDir dir("path-f2");
    const std::string root = make_root(dir);
    JAGE_CHECK(p::create_directories(p::join(root, "real/b")) && p::write_text(p::join(root, "real/b/x.txt"), "x"));
    JAGE_CHECK(p::create_directory_link(p::join(root, "real"), p::join(root, "link")));
    JAGE_CHECK(inside(root, "link/b/x.txt") && inside(root, "link/b/missing.txt") && inside(root, "link"));
}

JAGE_TEST(path, f3_a_link_that_points_out_is_refused_at_any_depth) {
    const jage::test::TempDir dir("path-f3");
    const std::string root = make_root(dir);
    JAGE_CHECK(p::create_directories(dir.child("outside")) && p::write_text(dir.child("outside/secret.txt"), "s"));
    JAGE_CHECK(p::create_directories(p::join(root, "a")) && p::create_directory_link(dir.child("outside"), p::join(root, "a/out")));
    JAGE_CHECK(outside(root, "a/out/secret.txt", "goes through the link"));
    JAGE_CHECK(outside(root, "a/out", "outside its root"));
    JAGE_CHECK(inside(root, "a/x/../ok.txt"));
}

JAGE_TEST(path, f4_a_dangling_link_is_refused_and_its_target_never_created) {
    const jage::test::TempDir dir("path-f4");
    const std::string root = make_root(dir);
    const std::string target = dir.child("nowhere");
    JAGE_CHECK(p::create_directory_link(target, p::join(root, "dangle")) && p::is_link(p::join(root, "dangle")));
    JAGE_CHECK(outside(root, "dangle", "points nowhere"));
    JAGE_CHECK(outside(root, "dangle/new.txt", "points nowhere"));
    JAGE_CHECK(!p::exists(target));
}

JAGE_TEST(path, f5_a_root_that_is_a_link_is_resolved_by_its_caller_and_an_unresolved_one_fails_closed) {
    const jage::test::TempDir dir("path-f5");
    const std::string real = make_root(dir);
    JAGE_CHECK(p::create_directories(p::join(real, "a")) && p::write_text(p::join(real, "a/x.txt"), "x"));
    const std::string link = dir.child("root-link");
    JAGE_CHECK(p::create_directory_link(real, link));
    const std::string resolved = p::resolved_path(link);
    JAGE_CHECK(resolved == real);
    JAGE_CHECK(inside(resolved, "a/x.txt") && inside(resolved, "a/new.txt") && inside(resolved, "new/x.txt"));
    JAGE_CHECK(outside(link, "a/x.txt", "outside its root"));
    JAGE_CHECK(outside(link, "new.txt", "pass the resolved root"));
}

JAGE_TEST(path, f6_the_root_in_another_case_on_a_case_insensitive_volume_is_contained_by_its_resolved_spelling) {
    const jage::test::TempDir dir("path-f6");
    JAGE_CHECK(p::create_directories(dir.child("CaseRoot/Sub")) && p::write_text(dir.child("CaseRoot/Sub/x.txt"), "x"));
    const std::string upper = dir.child("CASEROOT");
    if (!p::exists(upper)) {
        JAGE_CHECK(outside(upper, "Sub/x.txt", "does not exist"));
        return;
    }
    const std::string resolved = p::resolved_path(upper);
    JAGE_CHECK(resolved == p::resolved_path(dir.child("CaseRoot")) && p::file_name(resolved) == "CaseRoot");
    std::string full;
    JAGE_CHECK(inside(resolved, "Sub/x.txt", &full) && full == p::join(resolved, "Sub/x.txt"));
    JAGE_CHECK(inside(resolved, "sub/X.TXT") && inside(resolved, "SUB/new.txt"));
    JAGE_CHECK(outside(upper, "Sub/x.txt", "outside its root") && outside(upper, "new.txt", "pass the resolved root"));
}

JAGE_TEST(path, f7_a_missing_root_is_refused) {
    const jage::test::TempDir dir("path-f7");
    JAGE_CHECK(outside(dir.child("no-root"), "a.txt", "does not exist"));
    JAGE_CHECK(outside("", "a.txt", "has no root"));
}

JAGE_TEST(path, f8_a_mounted_root_is_checked_by_the_lexical_rules_alone) {
    const jage::test::TempDir dir("path-f8");
    const std::string mounted = dir.child("mounted-root");
    p::mount(mounted, std::make_shared<EmptyTree>());
    std::string full, error;
    const bool deep = p::path_inside(mounted, "packs/a/b.bin", full, error) && full == mounted + "/packs/a/b.bin";
    const bool climb = !p::path_inside(mounted, "packs/../../x", full, error) && error.find("climbs out") != std::string::npos;
    p::unmount(mounted);
    JAGE_CHECK(deep && climb);
    JAGE_CHECK(!p::exists(mounted));
}

JAGE_TEST(path, f9_a_path_of_more_than_300_characters_is_accepted_and_writable) {
    const jage::test::TempDir dir("path-f9");
    const std::string root = make_root(dir);
    std::string relative;
    for (int i = 0; i < 8; ++i) relative += std::string(40, static_cast<char>('a' + i)) + "/";
    relative += "file.txt";
    std::string full;
    JAGE_CHECK(relative.size() > 300 && inside(root, relative, &full));
    JAGE_CHECK(p::create_directories(p::parent_path(full)) && p::write_text(full, "long"));
    std::string text;
    JAGE_CHECK(inside(root, relative) && p::read_text(full, text) && text == "long");
}

JAGE_TEST(path, f10_a_directory_link_or_junction_out_in_the_middle_of_a_missing_tail_is_refused) {
    const jage::test::TempDir dir("path-f10");
    const std::string root = make_root(dir);
    JAGE_CHECK(p::create_directories(dir.child("outside")) && p::create_directories(p::join(root, "a/b")));
    JAGE_CHECK(p::create_directory_link(dir.child("outside"), p::join(root, "a/b/junction")));
    JAGE_CHECK(outside(root, "a/b/junction/new/deeper/x.txt", "goes through the link"));
}

JAGE_TEST(path, f11_a_chain_of_links_that_ends_outside_is_refused) {
    const jage::test::TempDir dir("path-f11");
    const std::string root = make_root(dir);
    JAGE_CHECK(p::create_directories(dir.child("outside")) && p::write_text(dir.child("outside/x.txt"), "x"));
    JAGE_CHECK(p::create_directory_link(dir.child("outside"), p::join(root, "second")));
    JAGE_CHECK(p::create_directory_link(p::join(root, "second"), p::join(root, "first")));
    JAGE_CHECK(outside(root, "first/x.txt", "goes through the link"));
    JAGE_CHECK(outside(root, "first", "outside its root"));
}

JAGE_TEST(path, f12_a_new_file_below_a_link_out_is_refused_before_anything_is_created) {
    const jage::test::TempDir dir("path-f12");
    const std::string root = make_root(dir);
    JAGE_CHECK(p::create_directories(dir.child("outside")) && p::create_directory_link(dir.child("outside"), p::join(root, "out")));
    std::string full, error;
    const bool accepted = p::path_inside(root, "out/new/deeper/f.txt", full, error);
    if (accepted) JAGE_CHECK(p::create_directories(p::parent_path(full)) && p::write_text(full, "leak"));
    std::vector<p::FileInfo> entries;
    JAGE_CHECK(!accepted && full.empty() && error.find("\"out/new/deeper/f.txt\"") != std::string::npos);
    JAGE_CHECK(p::list_directory(dir.child("outside"), entries) && entries.empty());
}

// A file link needs a privilege on Windows, so this one is registered on POSIX only; f10 covers the junction there.
#if !defined(_WIN32)
JAGE_TEST(path, f13_a_file_link_out_at_the_last_part_is_refused) {
    const jage::test::TempDir dir("path-f13");
    const std::string root = make_root(dir);
    JAGE_CHECK(p::create_directories(dir.child("outside")) && p::write_text(dir.child("outside/secret.txt"), "s"));
    JAGE_CHECK(::symlink(dir.child("outside/secret.txt").c_str(), p::join(root, "f.txt").c_str()) == 0);
    JAGE_CHECK(::symlink(p::join(root, "inner.txt").c_str(), p::join(root, "g.txt").c_str()) == 0 && p::write_text(p::join(root, "inner.txt"), "i"));
    JAGE_CHECK(outside(root, "f.txt", "goes through the link") && inside(root, "g.txt"));
}
#endif

JAGE_TEST(path, f14_a_hard_link_out_is_accepted_write_text_replaces_it_and_append_file_writes_through_it) {
    const jage::test::TempDir dir("path-f14");
    const std::string root = make_root(dir);
    JAGE_CHECK(p::create_directories(dir.child("outside")) && p::write_text(dir.child("outside/h.txt"), "outside"));
    JAGE_CHECK(hard_link(dir.child("outside/h.txt"), p::join(root, "h.txt")) && hard_link(dir.child("outside/h.txt"), p::join(root, "h2.txt")));
    std::string full, text;
    JAGE_CHECK(inside(root, "h.txt", &full) && p::write_text(full, "replaced"));
    JAGE_CHECK(p::read_text(dir.child("outside/h.txt"), text) && text == "outside");
    JAGE_CHECK(inside(root, "h2.txt", &full));
    p::AppendFile append;
    JAGE_CHECK(append.open(full) && append.write("+appended"));
    append.close();
    JAGE_CHECK(p::read_text(dir.child("outside/h.txt"), text) && text == "outside+appended");
}

#if defined(_WIN32)
JAGE_TEST(path, f15_a_file_with_a_third_party_reparse_tag_at_the_last_part_is_refused) {
    const jage::test::TempDir dir("path-f15");
    const std::string root = make_root(dir);
    const std::string tagged = p::join(root, "tagged.txt");
    JAGE_CHECK(p::write_text(tagged, "t") && inside(root, "tagged.txt"));
    const std::wstring w(tagged.begin(), tagged.end());
    REPARSE_GUID_DATA_BUFFER head{};
    head.ReparseTag = 0x00001A5Fu;
    head.ReparseGuid = GUID{0x5F1A2B3Cu, 0x4D5Eu, 0x4F60u, {0x81u, 0x92u, 0xA3u, 0xB4u, 0xC5u, 0xD6u, 0xE7u, 0xF8u}};
    constexpr std::size_t kHeader = offsetof(REPARSE_GUID_DATA_BUFFER, GenericReparseBuffer);
    unsigned long err = 0;
    const auto tag = [&](DWORD code, WORD data) {
        const HANDLE h = ::CreateFileW(w.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (h == INVALID_HANDLE_VALUE) { err = ::GetLastError(); return false; }
        head.ReparseDataLength = data;
        std::vector<std::uint8_t> buf(kHeader + data, 0);
        std::memcpy(buf.data(), &head, kHeader);
        std::memset(buf.data() + kHeader, 's', data);
        DWORD returned = 0;
        const bool ok = ::DeviceIoControl(h, code, buf.data(), static_cast<DWORD>(buf.size()), nullptr, 0, &returned, nullptr) != 0;
        if (!ok) err = ::GetLastError();
        ::CloseHandle(h);
        return ok;
    };
    const p::tests::HeldPrivilege links(L"SeCreateSymbolicLinkPrivilege");
    JAGE_CHECK(links.error == ERROR_SUCCESS || links.error == ERROR_NOT_ALL_ASSIGNED);
    if (!tag(FSCTL_SET_REPARSE_POINT, 8)) {
        if (err == ERROR_PRIVILEGE_NOT_HELD || err == ERROR_NOT_ALL_ASSIGNED) {
            std::printf("skipped: setting a third-party reparse tag needs a privilege this token lacks (Windows error %lu)\n", err);
            return;
        }
        std::printf("    setting a third-party reparse tag failed with Windows error %lu\n", err);
        JAGE_CHECK(err == ERROR_SUCCESS);
        return;
    }
    std::string full, error;
    p::PathRefusal why = p::PathRefusal::None;
    const bool accepted = p::path_inside(root, "tagged.txt", full, error, p::FolderItself::Refused, why);
    JAGE_CHECK(tag(FSCTL_DELETE_REPARSE_POINT, 0));
    JAGE_CHECK(!accepted && full.empty() && why == p::PathRefusal::Unexaminable && error.find("cannot be resolved") != std::string::npos);
}
#endif

JAGE_TEST(path, resolve_root_tells_a_resolved_root_from_a_missing_and_an_unresolvable_one) {
    const jage::test::TempDir dir("path-resolve");
    const std::string real = make_root(dir);
    std::string resolved;
    JAGE_CHECK(p::detail::resolve_root(dir.child("root") + "/", resolved) == p::detail::RootResolve::Resolved && resolved == real);
    JAGE_CHECK(p::detail::resolve_root(dir.child("none/deeper"), resolved) == p::detail::RootResolve::Missing && resolved.empty());
    JAGE_CHECK(p::detail::resolve_root("", resolved) == p::detail::RootResolve::Missing);
    JAGE_CHECK(p::create_directory_link(dir.child("nowhere"), dir.child("dangling-root")));
    JAGE_CHECK(p::detail::resolve_root(dir.child("dangling-root"), resolved) == p::detail::RootResolve::Unresolvable && resolved.empty());
#if !defined(_WIN32)
    if (::geteuid() == 0) {
        std::printf("skipped: the superuser reads a folder of mode 0, so the unresolvable root is not checked\n");
        return;
    }
    JAGE_CHECK(p::create_directories(dir.child("shut/assets")) && ::chmod(dir.child("shut").c_str(), 0) == 0);
    const p::detail::RootResolve shut = p::detail::resolve_root(dir.child("shut/assets"), resolved);
    std::string full, error;
    const bool refused_below = !p::path_inside(dir.child("shut/assets"), "x.png", full, error) && error.find("cannot be examined") != std::string::npos;
    JAGE_CHECK(::chmod(dir.child("shut").c_str(), 0700) == 0);
    JAGE_CHECK(shut == p::detail::RootResolve::Unresolvable && refused_below);
#endif
}

JAGE_TEST(path, a_root_with_a_trailing_slash_the_filesystem_root_loops_and_relative_link_targets) {
    const jage::test::TempDir dir("path-extra");
    const std::string root = make_root(dir);
    std::string full, error;
    JAGE_CHECK(p::path_inside(root + "/", "a/b.txt", full, error) && full == p::join(root, "a/b.txt"));
    JAGE_CHECK(p::create_directories(dir.child("outside")) && p::create_directories(p::join(root, "in/deep")));
    JAGE_CHECK(p::create_directory_link("../../outside", p::join(root, "in/up")));
    JAGE_CHECK(outside(root, "in/up/x.txt", "goes through the link"));
    JAGE_CHECK(p::create_directory_link("../in/deep", p::join(root, "in/side")));
    JAGE_CHECK(inside(root, "in/side/x.txt"));
#if !defined(_WIN32)
    JAGE_CHECK(p::path_inside("/", "jage-no-such-folder/y", full, error) && full == "/jage-no-such-folder/y");
    JAGE_CHECK(p::create_directory_link(p::join(root, "loop-b"), p::join(root, "loop-a")) && p::create_directory_link(p::join(root, "loop-a"), p::join(root, "loop-b")));
    JAGE_CHECK(outside(root, "loop-a/x.txt", "points nowhere"));
#endif
}

JAGE_TEST(path, l12_named_volumes_are_absolute_and_contained_below_mounted_volume_roots) {
    constexpr p::PathForm kVol = p::PathForm::NamedVolumes;
    JAGE_CHECK(p::is_absolute("/x", kVol) && p::is_absolute("vol:/x", kVol) && p::is_absolute("data_0:/", kVol) && p::is_absolute("app-1:/a/b", kVol));
    JAGE_CHECK(!p::is_absolute("vol:x", kVol) && !p::is_absolute("lib:rhi/flat.slang", kVol) && !p::is_absolute(":/x", kVol) && !p::is_absolute("1:/x", kVol));
    JAGE_CHECK(!p::is_absolute("vol:/x", kPosix) && !p::is_absolute("vol:/x", kWindows));
    JAGE_CHECK(refused("vol:/a/b", kVol, "is absolute") && refused("data_0:/", kVol, "is absolute"));
    JAGE_CHECK(folds("vol:a", "vol:a", kVol) && folds("lib:rhi/flat.slang", "lib:rhi/flat.slang", kVol) && folds("a/../b", "b", kVol));
    std::string folded, error;
    p::PathRefusal why = p::PathRefusal::None;
    JAGE_CHECK(!p::fold_relative("vol:/x", folded, error, p::FolderItself::Refused, kVol, why) && why == p::PathRefusal::Climbs);
    const p::ScopedNamedVolumes enable(true);
    JAGE_CHECK(!p::fold_relative("vol:/x", folded, error) && error.find("is absolute") != std::string::npos);
    why = p::PathRefusal::None;
    JAGE_CHECK(!p::fold_relative("vol:/x", folded, error, p::FolderItself::Refused, why) && why == p::PathRefusal::Climbs && error.find("is absolute") != std::string::npos);
    JAGE_CHECK(folds("vol:/x", "vol:/x", kPosix));  // explicit Posix form stays unchanged
    p::mount("vol:/", std::make_shared<EmptyTree>());
    p::mount("data:/root", std::make_shared<EmptyTree>());
    struct Unmount { ~Unmount() { p::unmount("vol:/"); p::unmount("data:/root"); } } unmount;
    std::string full, rel;
    JAGE_CHECK(p::path_inside("vol:/", "a/b.txt", full, error) && full == "vol:/a/b.txt");
    JAGE_CHECK(p::path_inside("data:/root/", "a/../b.txt", full, error) && full == "data:/root/b.txt");
    JAGE_CHECK(!p::path_inside("vol:/", "vol:/a.txt", full, error) && error.find("is absolute") != std::string::npos);
    JAGE_CHECK(!p::path_inside("data:/root", "../other/a.txt", full, error) && error.find("climbs out") != std::string::npos);
    const p::ResolvedRoot vol_root("vol:/");
    JAGE_CHECK(vol_root.resolved() == "vol:/" && vol_root.inside("sub/x.txt", full, error) && full == "vol:/sub/x.txt");
    JAGE_CHECK(vol_root.relative_of("vol:/sub/deep", rel, error) && rel == "sub/deep");
    JAGE_CHECK(!vol_root.relative_of("other:/sub", rel, error) && vol_root.below("vol:/sub", "x.txt", full, error) && full == "vol:/sub/x.txt");
    const p::ResolvedRoot sub_root("data:/root");
    JAGE_CHECK(sub_root.resolved() == "data:/root" && sub_root.relative_of("data:/root/a", rel, error) && rel == "a");
    JAGE_CHECK(!sub_root.relative_of("data:/other/a", rel, error));
}

#if !defined(_WIN32)
// Bug: relative_of turned the backslash of a name into a separator, so the part it gave named another file.
JAGE_TEST(path, the_part_below_a_root_keeps_a_backslash_of_a_name) {
    const jage::test::TempDir dir("part-backslash");
    const std::string root = make_root(dir);
    const p::ResolvedRoot held(root);
    std::string relative, error;
    JAGE_CHECK(held.relative_of(root + "/a\\b.txt", relative, error) && relative == "a\\b.txt");
    JAGE_CHECK(!held.relative_of(root + "\\b.txt", relative, error));
}
#endif
