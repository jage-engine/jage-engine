#pragma once
// A platform module of the tests' own: two parts in small archives, a licence the user accepts, its pins as a jage-tool-pins file (manual 28, "Platform modules").
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "archive_fixture.hpp"
#include "jage/build/tool_home.hpp"
#include "jage/core/json.hpp"
#include "jage/core/sha256.hpp"
#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace tool_home_fixture {
namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;

inline constexpr std::string_view kLicenceId = "fixture-licence";
// the licence text as the manifest holds it, entities and all, and as a user reads it
inline constexpr std::string_view kLicenceXml = "Fixture terms &amp; conditions for &lt;tests&gt;: accept them for yourself.\n";
inline constexpr std::string_view kLicenceText = "Fixture terms & conditions for <tests>: accept them for yourself.\n";

inline std::string manifest(std::string_view licence_xml) {
    return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<sdk:repository xmlns:sdk=\"http://example.invalid/sdk\">\n"
           "<license id=\"" + std::string(kLicenceId) + "\" type=\"text\">" + std::string(licence_xml) + "</license>\n"
           "<remotePackage path=\"tool\"><uses-license ref=\"" + std::string(kLicenceId) + "\"/></remotePackage>\n</sdk:repository>\n";
}

inline std::string prefix_of(std::string_view text) { return jage::core::sha256(text).hex().substr(0, b::kLicencePrefixDigits); }

struct Archive {
    std::string file;
    std::vector<std::uint8_t> bytes;
};

inline Archive tool_zip(std::string_view version, std::string_view reported) {
    return {"tool-" + std::string(version) + ".zip",
            archive_fixture::zip_of({{"pkg/source.properties", archive_fixture::bytes_of("# fixture\nPkg.Revision=" + std::string(reported) + "\n")},
                                     {"pkg/bin/run", archive_fixture::bytes_of("#!/bin/sh\nset -eu\necho run\n"), 0100755}})};
}
inline Archive kit_tar() {
    return {"kit-2.1.tar.gz", archive_fixture::tar_gz_of({{"jdk/Contents/Home/release", '0', archive_fixture::bytes_of("JAVA_VERSION=\"2.1\"\n"), ""},
                                                          {"jdk/Contents/Home/bin/java", '0', archive_fixture::bytes_of("java stand-in\n"), ""}})};
}

inline j::Value archive_json(const Archive& a, std::string_view format, std::string_view subpath, std::string_view tool, std::uint64_t unpacked = 64) {
    return j::Value(j::Object{{"host", j::Value("")}, {"url", j::Value("http://127.0.0.1:9/" + a.file)}, {"file", j::Value(a.file)},
                              {"sha256", j::Value(jage::core::sha256(std::span<const std::uint8_t>(a.bytes)).hex())}, {"size", j::Value(static_cast<std::uint64_t>(a.bytes.size()))},
                              {"unpacked", j::Value(unpacked)},
                              {"format", j::Value(format)}, {"strip", j::Value(1)}, {"home_subpath", j::Value(subpath)}, {"tools", j::Value(j::Array{j::Value(tool)})}});
}

// The pins of the module "android" with the parts tool <version> and kit 2.1; a shared tool keeps one folder for every revision.
inline std::string pins(std::string_view version, const Archive& tool, const Archive& kit, std::uint64_t tool_unpacked = 64, bool tool_shared = false) {
    const j::Value tool_part(j::Object{{"id", j::Value("tool")}, {"title", j::Value("Fixture tool")}, {"version", j::Value(version)}, {"licence", j::Value(kLicenceId)},
                                       {"folder", j::Value(tool_shared ? std::string("fx/tool/shared") : "fx/tool/" + std::string(version))}, {"shared_folder", j::Value(tool_shared)},
                                       {"archives", j::Value(j::Array{archive_json(tool, "zip", "", "bin/run", tool_unpacked)})},
                                       {"version_keys", j::Value(j::Array{j::Value(j::Object{{"file", j::Value("source.properties")}, {"key", j::Value("Pkg.Revision")}, {"value", j::Value(version)}})})}});
    const j::Value kit_part(j::Object{{"id", j::Value("kit")}, {"title", j::Value("Fixture kit")}, {"version", j::Value("2.1")}, {"licence", j::Value("fixture-free")},
                                      {"folder", j::Value("fx/kit-2.1")}, {"archives", j::Value(j::Array{archive_json(kit, "tar.gz", "Contents/Home", "bin/java")})},
                                      {"version_keys", j::Value(j::Array{j::Value(j::Object{{"file", j::Value("release")}, {"key", j::Value("JAVA_VERSION")}, {"value", j::Value("2.1")}})})}});
    const j::Value licences(j::Array{j::Value(j::Object{{"id", j::Value(kLicenceId)}, {"title", j::Value("Fixture licence")}, {"terms_url", j::Value("https://example.invalid/terms")}, {"accept", j::Value(true)}}),
                                     j::Value(j::Object{{"id", j::Value("fixture-free")}, {"title", j::Value("Fixture free licence")}, {"terms_url", j::Value("https://example.invalid/free")}, {"accept", j::Value(false)}})});
    const j::Value module(j::Object{{"platform", j::Value("android")}, {"licence_source", j::Value("http://127.0.0.1:9/repository.xml")}, {"licences", licences},
                                    {"parts", j::Value(j::Array{tool_part, kit_part})}});
    return j::write(j::Value(j::Object{{"format", j::Value(b::kToolPinsFormat)}, {"version", j::Value(std::int64_t{1})}, {"modules", j::Value(j::Array{module})}}));
}

// A home, a folder of archives with the licence manifest, and the pins of tool <version>.
struct Fixture {
    jage::test::TempDir tmp;
    std::string home, archives, pins_file;
    explicit Fixture(std::string_view tag, std::string_view version = "1.0") : tmp(tag), home(tmp.child("home")), archives(tmp.child("archives")), pins_file(tmp.child("pins.json")) {
        const Archive tool = tool_zip(version, version), kit = kit_tar();
        JAGE_CHECK(p::create_directories(home) && p::create_directories(archives));
        JAGE_CHECK(p::write_file(p::join(archives, tool.file), tool.bytes) && p::write_file(p::join(archives, kit.file), kit.bytes));
        JAGE_CHECK(p::write_text(p::join(archives, "repository.xml"), manifest(kLicenceXml)));
        JAGE_CHECK(p::write_text(pins_file, pins(version, tool, kit)));
    }
    [[nodiscard]] bool table(b::ModuleTable& t, std::string_view version = "1.0") const {
        const Archive tool = tool_zip(version, version), kit = kit_tar();
        if (!p::exists(p::join(archives, tool.file)) && !p::write_file(p::join(archives, tool.file), tool.bytes)) return false;
        t.platform = "android";
        std::string error;
        return t.read_pins(pins(version, tool, kit), error);
    }
    [[nodiscard]] b::ModuleInstallOptions options(bool accept = true) const {
        b::ModuleInstallOptions o;
        o.home = home;
        o.archives = archives;
        if (accept) o.accept.emplace_back(std::string(kLicenceId), prefix_of(kLicenceText));
        return o;
    }
    [[nodiscard]] std::string tools() const { return b::tool_home(home); }
};

}  // namespace tool_home_fixture
