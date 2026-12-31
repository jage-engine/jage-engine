#include <cstdio>
#include <string>
#include <vector>

#include "jage/build/build.hpp"
#include "jage/build/pack.hpp"
#include "jage/build/patch.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;

namespace {
const std::string kHash = jage::core::sha256(std::string_view("x")).hex();

bool refused(const std::string& json, const std::string& named) {
    j::Value v;
    j::ParseError perr;
    if (!j::parse(json, v, perr)) { std::printf("    unparsed: %s\n", json.c_str()); return false; }
    b::ChunkIndex index;
    std::string error;
    const bool ok = !b::index_from_json(v, index, error) && error.find(named) != std::string::npos;
    if (!ok) std::printf("    %s -> %s\n", json.c_str(), error.c_str());
    return ok;
}
std::vector<std::uint8_t> bytes_of_hex(std::string_view hex) {
    auto digit = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    std::vector<std::uint8_t> out;
    for (std::size_t i = 0; i + 1 < hex.size(); i += 2) out.push_back(static_cast<std::uint8_t>(digit(hex[i]) * 16 + digit(hex[i + 1])));
    return out;
}
std::string index_with(const std::string& file, const std::string& content = "") {
    return R"({"format":"jage-chunks","chunk":1048576,"files":[)" + file + R"(],"content":[)" + content + "]}";
}

// a build folder whose manifest.json is signed with the development key
jage::test::TempDir signed_build(const std::string& tag, const std::string& manifest) {
    jage::test::TempDir dir_tmp_1(tag, false);
    const std::string& dir = dir_tmp_1.path();
    JAGE_CHECK(p::create_directories(dir));
    const std::vector<std::uint8_t> bytes(manifest.begin(), manifest.end());
    JAGE_CHECK(p::write_file(p::join(dir, "manifest.json"), bytes) && p::write_text(p::join(dir, "manifest.sig"), b::SigningKey::development().sign_hex(bytes) + "\n"));
    return dir_tmp_1;
}
std::string manifest_with(const std::string& files, const std::string& packs, const std::string& content) {
    const std::string empty = jage::core::sha256(std::string_view("")).hex();
    return R"({"version":2,"identity":{"runtime":")" + empty + R"(","code":")" + empty + R"(","content":")" + empty + R"(","build":"b"},"files":[)" + files + R"(],"packs":[)" + packs + R"(],"content":[)" + content + "]}";
}
bool open_refused(const std::string& tag, const std::string& manifest, const std::string& named) {
    const jage::test::TempDir dir_tmp = signed_build(tag, manifest);
    const std::string& dir = dir_tmp.path();
    b::Content c;
    std::string error;
    const bool ok = !c.open(dir, b::SigningKey::development().public_hex(), error) && error.find(named) != std::string::npos;
    if (!ok) std::printf("    %s -> %s\n", manifest.c_str(), error.c_str());
    (void)p::remove_directory(dir);
    return ok;
}
}  // namespace

JAGE_TEST(patch_malformed, chunk_index_with_missing_members_is_refused_by_name) {
    // the audit's 73 bytes: a file entry without members
    JAGE_CHECK(refused(R"({"format": "jage-chunks", "chunk": 1048576, "files": [{}], "content": []})", "chunk index file 0 has no string member 'path'"));
    JAGE_CHECK(refused(index_with(R"({"path":"a","hash":")" + kHash + R"(","chunks":[]})"), "no integer member 'size'"));
    JAGE_CHECK(refused(index_with(R"({"path":"a","size":0,"chunks":[]})"), "no string member 'hash'"));
    JAGE_CHECK(refused(index_with(R"({"path":"a","size":0,"hash":")" + kHash + R"("})"), "no array member 'chunks'"));
    JAGE_CHECK(refused(index_with(R"({"path":"a","size":-1,"hash":")" + kHash + R"(","chunks":[]})"), "negative 'size'"));
    JAGE_CHECK(refused(index_with(R"({"path":"a","size":3000000,"hash":")" + kHash + R"(","chunks":[")" + kHash + R"("]})"), "lists 1 chunks for 3000000 bytes"));
    JAGE_CHECK(refused(index_with("7"), "chunk index file 0 is not an object"));
    JAGE_CHECK(refused(index_with("", R"({"path":"a","hash":")" + kHash + R"(","size":1})"), "chunk index content 0 has no string member 'pack'"));
    JAGE_CHECK(refused(R"({"format":"jage-chunks","chunk":-5,"files":[]})", "the chunk index has no chunk size"));
    // a complete entry reads
    j::Value v;
    j::ParseError perr;
    b::ChunkIndex index;
    std::string error;
    JAGE_CHECK(j::parse(index_with(R"({"path":"a","size":1,"hash":")" + kHash + R"(","chunks":[")" + kHash + R"("]})", R"({"path":"a","hash":"h","pack":"p","size":1})"), v, perr) && b::index_from_json(v, index, error) && index.files.size() == 1 && index.content.size() == 1);
    // the previous build's unsigned manifest beside its files: the same rule
    const jage::test::TempDir dir_tmp_2("patch-manifest", false);
    const std::string& dir = dir_tmp_2.path();
    JAGE_CHECK(p::create_directories(dir) && p::write_text(p::join(dir, "manifest.json"), R"({"files":[{"path":"a"}],"packs":[],"content":[]})"));
    JAGE_CHECK(!b::index_build(dir, 0, index, error) && error.find("manifest.json file 0 has no string member 'class'") != std::string::npos);
    JAGE_CHECK(p::write_text(p::join(dir, "manifest.json"), R"({"files":[],"packs":[{"file":"../../outside.jagepack"}],"content":[]})"));
    JAGE_CHECK(!b::index_build(dir, 0, index, error) && error.find("outside the build folder") != std::string::npos);
    JAGE_CHECK(p::write_text(p::join(dir, "manifest.json"), R"({"files":[],"packs":[],"content":[{"path":"a","hash":"h","size":1}]})"));
    JAGE_CHECK(!b::index_build(dir, 0, index, error) && error.find("manifest.json content 0 has no integer member 'pack'") != std::string::npos);
    (void)p::remove_directory(dir);
}

JAGE_TEST(patch_malformed, signed_manifest_with_missing_members_is_refused_by_name) {
    JAGE_CHECK(open_refused("manifest-file-hash", manifest_with(R"({"path":"a","class":"data","size":1})", "", ""), "manifest.json file 0 has no string member 'hash'"));
    JAGE_CHECK(open_refused("manifest-file-class", manifest_with(R"({"path":"a","size":1,"hash":")" + kHash + R"("})", "", ""), "manifest.json file 0 has no string member 'class'"));
    JAGE_CHECK(open_refused("manifest-file-size", manifest_with(R"({"path":"a","class":"data","hash":")" + kHash + R"("})", "", ""), "manifest.json file 0 has no integer member 'size'"));
    JAGE_CHECK(open_refused("manifest-file-path", manifest_with(R"({"path":"/etc/hosts","class":"data","size":1,"hash":")" + kHash + R"("})", "", ""), "manifest.json lists /etc/hosts badly"));
    JAGE_CHECK(open_refused("manifest-pack-file", manifest_with("", R"({"size":1,"table":"t","name":"n"})", ""), "manifest.json pack 0 has no string member 'file'"));
    JAGE_CHECK(open_refused("manifest-content-pack", manifest_with("", "", R"({"path":"a","hash":")" + kHash + R"(","size":1})"), "manifest.json content 0 has no integer member 'pack'"));
    JAGE_CHECK(open_refused("manifest-content-path", manifest_with("", "", R"({"hash":")" + kHash + R"(","size":1,"pack":0})"), "manifest.json content 0 has no string member 'path'"));
}

JAGE_TEST(patch_malformed, a_binary_diff_cannot_name_a_file_larger_than_its_streams_can_build) {
    // a new size of 3003126060 over streams that hold a few bytes
    const std::vector<std::uint8_t> naming = bytes_of_hex(
        "4a414745424446312c1100b30000000030000000000000001a00000000000000789cbbc0ce00063a8c101a060c3850f917beff07030056e408fe00100000000000002300000000000000789c631805a360148c8251300a46c1281805a360148c8251300a46c1b00700100000012c010000000000000c00000000000000789c9b300a8806003bd9a8c1");
    JAGE_CHECK(naming.size() == 137);
    std::vector<std::uint8_t> out;
    std::string error;
    JAGE_CHECK(!b::binary_patch({}, naming, out, error) && error == "the binary diff leaves the file short" && out.empty());
    // a diff of two real files still applies, and the same diff with its new size raised to 4 GiB is refused alike
    std::vector<std::uint8_t> before(3000), after;
    for (std::size_t i = 0; i < before.size(); ++i) before[i] = static_cast<std::uint8_t>(i * 7 + (i >> 5));
    after = before;
    after[100] ^= 0x5A;
    after.insert(after.begin() + 2000, {1, 2, 3, 4, 5});
    std::vector<std::uint8_t> diff = b::binary_diff(before, after);
    JAGE_CHECK(b::binary_patch(before, diff, out, error) && out == after);
    for (int i = 0; i < 8; ++i) diff[8 + static_cast<std::size_t>(i)] = i == 4 ? 1 : 0;
    JAGE_CHECK(!b::binary_patch(before, diff, out, error) && error == "the binary diff leaves the file short" && out.empty());
}

// A start reads a built game's identity from the manifest's head: the content and asset lists, as long as the game is large, are never parsed.
JAGE_TEST(manifest_head, the_head_parses_without_the_content_and_asset_lists) {
    const std::string text = R"({"format": "jage-build", "version": 2, "identity": {"project": "Big", "build": "b1"}, "files": [], "content": [{"path": broken}], "player": {"project": "p"}, "assets": [nonsense, {"a": }]})";
    j::Value whole, head;
    j::ParseError error;
    JAGE_CHECK(!j::parse(text, whole, error));
    JAGE_CHECK(b::parse_manifest_head(text, head, error));
    const j::Value* id = head.find("identity");
    JAGE_CHECK(id != nullptr && id->find("project") != nullptr && id->find("project")->as_string() == "Big");
    JAGE_CHECK(head.find("content") != nullptr && head.find("content")->as_array().empty() && head.find("assets") != nullptr && head.find("assets")->as_array().empty());
    JAGE_CHECK(head.find("player") != nullptr && head.find("player")->find("project")->as_string() == "p");
}
