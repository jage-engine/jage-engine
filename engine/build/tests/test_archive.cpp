// build::unpack_archive: Python's zip and tar.gz of one tree, a zip64 archive, and every refusal of manual 28, "Downloads and archives".
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/image.hpp"
#include "jage/build/archive.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"
#include "archive_fixture.hpp"

namespace b = jage::build;
namespace p = jage::platform;

namespace {

using namespace archive_fixture;

std::string fixture(const char* name) { return p::join(JAGE_ARCHIVE_FIXTURES, name); }

// Every path below `root` with what it is: a file's size, hash and executable bit, a folder, a link's target.
void walk(const std::string& root, const std::string& rel, std::map<std::string, std::string>& out) {
    std::vector<p::FileInfo> entries;
    if (!p::list_directory(rel.empty() ? root : p::join(root, rel), entries)) return;
    for (const p::FileInfo& e : entries) {
        const std::string child = rel.empty() ? e.name : rel + "/" + e.name;
        const std::string path = p::join(root, child);
        if (e.link) { out[child] = "link"; continue; }
        if (e.directory) { out[child] = "folder"; walk(root, child, out); continue; }
        std::vector<std::uint8_t> bytes;
        (void)p::read_file(path, bytes);
        out[child] = "file " + std::to_string(bytes.size()) + " " + jage::core::sha256(bytes).hex() + (p::is_executable(path) ? " x" : "");
    }
}

#if !defined(_WIN32)
// Every link below `root` resolves inside it.
bool links_stay_inside(const std::string& root) {
    std::map<std::string, std::string> tree;
    walk(root, "", tree);
    const std::string real_root = p::resolved_path(root);
    for (const auto& [path, what] : tree) {
        if (what != "link") continue;
        const std::string real = p::resolved_path(p::join(root, path));
        std::printf("    %s resolves to %s\n", path.c_str(), real.c_str());
        if (!real.empty() && real != real_root && !real.starts_with(real_root + "/")) return false;
    }
    return true;
}
#endif

// The volume of `dir` takes "Case" and "case" for one name.
bool case_insensitive_volume(const jage::test::TempDir& tmp) {
    const std::string probe = tmp.child("CaseProbe");
    return p::write_text(probe, "x") && p::exists(tmp.child("caseprobe"));
}

bool nothing_left(const std::string& dest) {
    std::vector<p::FileInfo> entries;
    if (p::exists(dest) || !p::list_directory(std::string(p::parent_path(dest)), entries)) return false;
    for (const p::FileInfo& e : entries) if (e.name.starts_with(std::string(p::file_name(dest)) + ".partial-")) return false;
    return true;
}

// Unpacks bytes written to a file; true when refused with `phrase` in the error and nothing left at the destination.
bool refused(const jage::test::TempDir& tmp, const std::string& tag, const std::vector<std::uint8_t>& archive, b::ArchiveFormat format, const std::string& phrase, const b::UnpackLimits& limits = {}) {
    const std::string file = tmp.child(tag + (format == b::ArchiveFormat::Zip ? ".zip" : ".tar.gz")), dest = tmp.child(tag);
    if (!p::write_file(file, archive)) return false;
    std::string error;
    const bool ok = b::unpack_archive(file, format, 0, dest, limits, error);
    std::printf("    %s: %s\n", tag.c_str(), ok ? "unpacked" : error.c_str());
    return !ok && error.find(phrase) != std::string::npos && nothing_left(dest);
}

}  // namespace

JAGE_TEST(archive, python_s_zip_and_tar_gz_of_one_tree_unpack_to_the_same_tree) {
    jage::test::TempDir tmp("archive-tree");
    std::string error;
    const std::string from_zip = tmp.child("zip"), from_tar = tmp.child("tar");
    JAGE_CHECK(b::unpack_archive(fixture("tree.zip"), b::ArchiveFormat::Zip, 1, from_zip, {}, error));
    JAGE_CHECK(b::unpack_archive(fixture("tree.tar.gz"), b::ArchiveFormat::TarGz, 1, from_tar, {}, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    std::map<std::string, std::string> zip_tree, tar_tree;
    walk(from_zip, "", zip_tree);
    walk(from_tar, "", tar_tree);
    JAGE_CHECK(zip_tree == tar_tree && !zip_tree.empty());
    for (const auto& [path, what] : zip_tree) std::printf("    %s: %s\n", path.c_str(), what.substr(0, 20).c_str());
    std::string text;
    JAGE_CHECK(p::read_text(p::join(from_zip, "README.txt"), text) && text == "a file\n");
    JAGE_CHECK(p::read_text(p::join(from_tar, "bin/run-link"), text) && text == "#!/bin/sh\necho run\n");  // through the link, or its copy; lint: script-bytes
    JAGE_CHECK(p::exists(p::join(from_tar, "lib/current/deep/data.bin")) && zip_tree.at("lib/nested/deep/data.bin").starts_with("file 100000 "));
#if !defined(_WIN32)
    JAGE_CHECK(zip_tree.size() == 11);
    JAGE_CHECK(p::is_executable(p::join(from_zip, "bin/run")) && p::is_executable(p::join(from_tar, "bin/run-copy")) && !p::is_executable(p::join(from_tar, "README.txt")));
    JAGE_CHECK(p::is_link(p::join(from_zip, "bin/run-link")) && p::is_link(p::join(from_tar, "lib/current")));
    JAGE_CHECK(zip_tree.at("bin/run-link") == "link" && !p::is_link(p::join(from_tar, "bin/run-copy")));
#else
    JAGE_CHECK(!p::is_link(p::join(from_zip, "bin/run-link")) && zip_tree.at("lib/current") == "folder");
#endif
    JAGE_CHECK(!b::unpack_archive(fixture("tree.zip"), b::ArchiveFormat::Zip, 1, from_zip, {}, error) && error.find("exists") != std::string::npos);
}

JAGE_TEST(archive, a_zip64_archive_unpacks) {
    jage::test::TempDir tmp("archive-zip64");
    std::vector<std::uint8_t> big(300000);
    for (std::size_t i = 0; i < big.size(); ++i) big[i] = static_cast<std::uint8_t>(i % 13);
    const std::string file = tmp.child("zip64.zip"), dest = tmp.child("out");
    JAGE_CHECK(p::write_file(file, zip_of({{"top/a.bin", big}, {"top/sub/b.txt", bytes_of("zip64\n"), 0100755}}, true)));
    std::string error;
    JAGE_CHECK(b::unpack_archive(file, b::ArchiveFormat::Zip, 1, dest, {}, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    std::vector<std::uint8_t> read;
    std::string text;
    JAGE_CHECK(p::read_file(p::join(dest, "a.bin"), read) && read == big && p::read_text(p::join(dest, "sub/b.txt"), text) && text == "zip64\n");
}

JAGE_TEST(archive, paths_out_of_the_root_links_out_of_it_and_archives_over_the_limits_are_refused) {
    jage::test::TempDir tmp("archive-refusals");
    using F = b::ArchiveFormat;
    const std::vector<std::uint8_t> one = bytes_of("x");
    // paths
    JAGE_CHECK(refused(tmp, "absolute", zip_of({{"/etc/x", one}}), F::Zip, "an absolute path"));
    JAGE_CHECK(refused(tmp, "drive", zip_of({{"C:/x", one}}), F::Zip, "an absolute path"));
    JAGE_CHECK(refused(tmp, "dotdot", tar_gz_of({{"a/../../x", '0', one, ""}}), F::TarGz, "a .. part"));
    JAGE_CHECK(refused(tmp, "backslash", zip_of({{"a\\..\\x", one}}), F::Zip, "a backslash"));
    // links
    JAGE_CHECK(refused(tmp, "link-up", zip_of({{"a/l", bytes_of("../../x"), 0120777}}), F::Zip, "points outside the archive"));
    JAGE_CHECK(refused(tmp, "link-absolute", tar_gz_of({{"l", '2', {}, "/etc/passwd"}}), F::TarGz, "points outside the archive"));
    JAGE_CHECK(refused(tmp, "link-through", tar_gz_of({{"a/sub/f", '0', one, ""}, {"a/l", '2', {}, "sub"}, {"a/m", '2', {}, "l/../.."}}), F::TarGz, "through another link"));
    JAGE_CHECK(refused(tmp, "link-below", tar_gz_of({{"l", '2', {}, "sub"}, {"l/m", '2', {}, "x"}}), F::TarGz, "lies below the link"));
    JAGE_CHECK(refused(tmp, "write-through", tar_gz_of({{"l", '2', {}, "sub"}, {"l/f", '0', one, ""}}), F::TarGz, "both a link"));
    JAGE_CHECK(refused(tmp, "device", tar_gz_of({{"dev", '3', {}, ""}}), F::TarGz, "a character device"));
    JAGE_CHECK(refused(tmp, "sparse", tar_gz_of({{"././@PaxHeader", 'x', bytes_of("22 GNU.sparse.major=1\n22 GNU.sparse.minor=0\n"), ""}, {"f", '0', one, ""}}), F::TarGz, "a sparse file"));
    // a zip whose local header names another entry, and one whose central directory holds more than it counts
    std::vector<std::uint8_t> renamed = zip_of({{"a.txt", one}});
    renamed[30] = 'b';
    JAGE_CHECK(refused(tmp, "local-name", renamed, F::Zip, "its local header names b.txt"));
    std::vector<std::uint8_t> uncounted = zip_of({{"a", one}, {"b", one}});
    uncounted[uncounted.size() - 22 + 8] = 1;
    uncounted[uncounted.size() - 22 + 10] = 1;
    JAGE_CHECK(refused(tmp, "uncounted", uncounted, F::Zip, "holds more than its 1 entries"));
#if defined(_WIN32)
    JAGE_CHECK(refused(tmp, "stream", zip_of({{"dir/a:b", one}}), F::Zip, "a character Windows does not allow"));
    JAGE_CHECK(refused(tmp, "device-name", tar_gz_of({{"lib/con.txt", '0', one, ""}}), F::TarGz, "the Windows device name CON"));
    JAGE_CHECK(refused(tmp, "trailing-dot", tar_gz_of({{"lib/x.", '0', one, ""}}), F::TarGz, "ending in a dot"));
#endif
    // limits: entries and bytes, declared and streamed, and a bomb whose header understates what it inflates to
    b::UnpackLimits tight;
    tight.max_entries = 2;
    tight.max_bytes = 1000;
    JAGE_CHECK(refused(tmp, "entries-zip", zip_of({{"a", one}, {"b", one}, {"c", one}}), F::Zip, "more than 2 entries", tight));
    JAGE_CHECK(refused(tmp, "entries-tar", tar_gz_of({{"a", '0', one, ""}, {"b", '0', one, ""}, {"c", '0', one, ""}}), F::TarGz, "more than 2 entries", tight));
    const std::vector<std::uint8_t> zeros(5000, 0);
    JAGE_CHECK(refused(tmp, "bytes-zip", zip_of({{"z", zeros}}), F::Zip, "more than 1000 bytes", tight));
    JAGE_CHECK(refused(tmp, "bytes-tar", tar_gz_of({{"z", '0', zeros, ""}}), F::TarGz, "more than 1000 bytes", tight));
    const std::vector<std::uint8_t> mega(std::size_t{1} << 20, 0);
    JAGE_CHECK(refused(tmp, "bomb", zip_of({{"bomb", mega, 0100644, 1000}}), F::Zip, "over its limit"));
}

JAGE_TEST(archive, a_cut_archive_leaves_no_folder) {
    jage::test::TempDir tmp("archive-cut");
    std::vector<std::uint8_t> zip, gz;
    JAGE_CHECK(p::read_file(fixture("tree.zip"), zip) && p::read_file(fixture("tree.tar.gz"), gz));
    zip.resize(zip.size() - 30);
    gz.resize(gz.size() / 2);
    JAGE_CHECK(refused(tmp, "cut-zip", zip, b::ArchiveFormat::Zip, "no end of central directory"));
    JAGE_CHECK(refused(tmp, "cut-tar", gz, b::ArchiveFormat::TarGz, "truncated"));
}

JAGE_TEST(archive, link_names_that_differ_only_in_case_never_reach_outside_the_root) {
    jage::test::TempDir tmp("archive-case");
    const bool folded = case_insensitive_volume(tmp);
    std::printf("    the volume is case-%s\n", folded ? "insensitive" : "sensitive");
    const std::vector<std::pair<std::string, std::vector<std::uint8_t>>> archives = {
        {"below", tar_gz_of({{"DIR", '2', {}, "."}, {"dir/x", '2', {}, ".."}})},
        {"through", tar_gz_of({{"p/L", '2', {}, "."}, {"p/m", '2', {}, "l/../.."}})},
    };
    for (const auto& [tag, archive] : archives) {
        const std::string file = tmp.child(tag + ".tar.gz"), dest = tmp.child(tag);
        JAGE_CHECK(p::write_file(file, archive));
        std::string error;
        const bool ok = b::unpack_archive(file, b::ArchiveFormat::TarGz, 0, dest, {}, error);
        std::printf("    %s: %s\n", tag.c_str(), ok ? "unpacked" : error.c_str());
#if defined(_WIN32)
        JAGE_CHECK(!ok && nothing_left(dest));
#else
        // a case-insensitive volume makes `dir` the link `DIR`, so the lexical check alone lets a link leave the root
        JAGE_CHECK(folded ? !ok && nothing_left(dest) : ok && links_stay_inside(dest));
#endif
    }
}

JAGE_TEST(archive, a_link_to_a_folder_that_holds_it_and_copies_for_links_obey_the_limits) {
    jage::test::TempDir tmp("archive-link-copies");
    const std::vector<std::uint8_t> six_hundred(600, 'a');
    const std::string file = tmp.child("ancestor.tar.gz"), dest = tmp.child("ancestor");
    JAGE_CHECK(p::write_file(file, tar_gz_of({{"a/f", '0', six_hundred, ""}, {"a/l", '2', {}, "."}})));
    std::string error;
    const bool ancestor = b::unpack_archive(file, b::ArchiveFormat::TarGz, 0, dest, {}, error);
    std::printf("    ancestor: %s\n", ancestor ? "unpacked" : error.c_str());
    b::UnpackLimits tight;
    tight.max_bytes = 1000;
    const std::vector<std::uint8_t> twice = tar_gz_of({{"a/f", '0', six_hundred, ""}, {"b", '2', {}, "a"}, {"c", '2', {}, "a/f"}});
#if defined(_WIN32)
    // a link becomes a copy here: one of its own folder would copy without end, and every copy counts
    JAGE_CHECK(!ancestor && error.find("names a folder that holds it") != std::string::npos && nothing_left(dest));
    JAGE_CHECK(refused(tmp, "copies", twice, b::ArchiveFormat::TarGz, "more than 1000 bytes", tight));
#else
    JAGE_CHECK(ancestor && p::is_link(p::join(dest, "a/l")) && links_stay_inside(dest));
    const std::string twice_file = tmp.child("copies.tar.gz"), twice_dest = tmp.child("copies");
    JAGE_CHECK(p::write_file(twice_file, twice) && b::unpack_archive(twice_file, b::ArchiveFormat::TarGz, 0, twice_dest, tight, error));
#endif
}

JAGE_TEST(archive, gnu_long_names_unpack_and_their_paths_are_checked_like_any_other) {
    jage::test::TempDir tmp("archive-gnu-long");
    const std::string long_name = "tool/" + std::string(150, 'n') + "/bin/run";
    std::vector<std::uint8_t> name_record = bytes_of(long_name);
    name_record.push_back(0);
    const std::string file = tmp.child("long.tar.gz"), dest = tmp.child("long");
    JAGE_CHECK(p::write_file(file, tar_gz_of({{"././@LongLink", 'L', name_record, ""}, {"tool/short", '0', bytes_of("long\n"), ""}, {"tool/v7/", '\0', {}, ""}, {"tool/v7/f", '0', bytes_of("v7\n"), ""}})));
    std::string error, text;
    JAGE_CHECK(b::unpack_archive(file, b::ArchiveFormat::TarGz, 1, dest, {}, error));
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(p::read_text(p::join(dest, std::string(150, 'n') + "/bin/run"), text) && text == "long\n" && !p::exists(p::join(dest, "short")));
    JAGE_CHECK(p::is_directory(p::join(dest, "v7")) && p::read_text(p::join(dest, "v7/f"), text) && text == "v7\n");  // a V7 folder: no type, a trailing slash
    std::vector<std::uint8_t> escape = bytes_of("tool/../../escape");
    escape.push_back(0);
    JAGE_CHECK(refused(tmp, "long-dotdot", tar_gz_of({{"././@LongLink", 'L', escape, ""}, {"tool/innocent", '0', bytes_of("x"), ""}}), b::ArchiveFormat::TarGz, "a .. part"));
    std::vector<std::uint8_t> link_escape = bytes_of("../../etc/passwd");
    link_escape.push_back(0);
    JAGE_CHECK(refused(tmp, "long-link", tar_gz_of({{"././@LongLink", 'K', link_escape, ""}, {"l", '2', {}, "harmless"}}), b::ArchiveFormat::TarGz, "points outside the archive"));
}
