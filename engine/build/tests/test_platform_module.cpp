// The platform modules' tool home: the Android pins, install, verify, an update beside, prune, refusals, the lock and the lookup order of a build (manual 28, "Platform modules").
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "jage/build/android.hpp"
#include "jage/build/archive_names.hpp"
#include "jage/build/platform_module.hpp"
#include "jage/build/run_tool.hpp"
#include "jage/build/tool_home.hpp"
#include "jage/core/json.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "package_fixture.hpp"
#include "tool_home_fixture.hpp"

namespace b = jage::build;
namespace p = jage::platform;
namespace a = jage::build::android;
namespace j = jage::core::json;
using namespace tool_home_fixture;

namespace {

bool has(const std::string& text, std::string_view what) {
    if (text.find(what) != std::string::npos) return true;
    std::printf("    expected \"%.*s\" in: %s\n", static_cast<int>(what.size()), what.data(), text.c_str());
    return false;
}

const b::PartState* state_of(const std::vector<b::PartState>& states, std::string_view id) {
    const auto it = std::find_if(states.begin(), states.end(), [&](const b::PartState& s) { return s.id == id; });
    return it == states.end() ? nullptr : &*it;
}

std::string state_text(const std::vector<b::PartState>& states, std::string_view id) {
    const b::PartState* s = state_of(states, id);
    return s == nullptr ? std::string("absent") : s->state + " " + s->installed_version;
}

std::string record(std::string_view id, std::string_view version, std::int64_t format_version = 1) {
    return j::write(j::Value(j::Object{{"format", j::Value(b::kToolPartFormat)}, {"version", j::Value(format_version)}, {"id", j::Value(id)}, {"part_version", j::Value(version)},
                                       {"files", j::Value(1)}, {"bytes", j::Value(1)}}));
}

// A tool home that answers the real Android pins: each part's record, version keys and tool files, nothing more.
void fabricate_android(const std::string& tools) {
    const std::string host = b::tool_host();
    for (const b::ToolPart& part : a::tool_parts()) {
        const std::string folder = b::tool_part_folder(tools, part), root = b::tool_part_root(tools, part, host);
        JAGE_CHECK(p::create_directories(root));
        JAGE_CHECK(p::write_text(p::join(folder, std::string(b::kToolPartFile)), record(part.id, part.version)));
        std::map<std::string, std::string> files;
        for (const b::ToolVersionKey& k : part.version_keys) files[std::string(k.file)] += std::string(k.key) + "=" + std::string(k.value) + "\n";
        for (const auto& [file, text] : files) JAGE_CHECK(p::write_text(p::join(root, file), text));
        const b::ToolArchive* archive = b::archive_for_host(part, host);
        JAGE_CHECK(archive != nullptr);
        if (archive == nullptr) continue;
        for (const std::string_view t : archive->tools) {
            const std::string file = p::join(root, std::string(t));
            JAGE_CHECK(p::create_directories(p::parent_path(file)) && p::write_text(file, "stand-in"));
        }
    }
}

}  // namespace

JAGE_TEST(platform_module, the_android_pins_name_an_archive_and_version_keys_for_three_hosts) {
    const b::PlatformModule* m = b::find_platform_module("android");
    JAGE_CHECK(m != nullptr);
    if (m == nullptr) return;
    JAGE_CHECK(m->parts().size() == 6 && m->licence_source() == a::kRepositoryManifest);
    for (const b::ToolPart& part : m->parts()) {
        // a part of one file (bundletool's jar) is checked by its hash at every build, an unpacked one by its version keys
        const bool single = part.id == "bundletool";
        JAGE_CHECK(part.version_keys.empty() == single && !part.folder.empty() && part.on_request == single);
        for (const std::string_view host : {"macos-arm64", "linux-x64", "windows-x64"}) {
            const b::ToolArchive* x = b::archive_for_host(part, host);
            JAGE_CHECK(x != nullptr && x->size > 0 && x->unpacked > 0 && x->sha256.size() == 64 && x->url.starts_with("https://") && x->url.ends_with(x->file) && !x->tools.empty() &&
                       (single ? x->format == b::kSingleFileFormat && x->unpacked == x->size && x->tools[0] == x->file : x->format == "zip" || x->format == "tar.gz"));
        }
        const auto licence = std::find_if(m->licences().begin(), m->licences().end(), [&](const b::ToolLicence& l) { return l.id == part.licence; });
        JAGE_CHECK(licence != m->licences().end());
        if (licence != m->licences().end()) JAGE_CHECK(licence->accept == (part.id != "jdk" && part.id != "bundletool"));
    }
    const b::ToolPart* bundletool = a::tool_part("bundletool");
    JAGE_CHECK(bundletool != nullptr && bundletool->version == a::kBundletool && b::archive_for_host(*bundletool, "linux-x64")->sha256 == a::kBundletoolSha256 &&
               b::archive_for_host(*bundletool, "linux-x64")->file == a::kBundletoolJar);
    JAGE_CHECK(a::tool_part("ndk") != nullptr && a::tool_part("ndk")->csharp_only && a::tool_part("ndk")->version == a::kNdk);
    JAGE_CHECK(a::tool_part("build-tools")->version == a::kBuildTools && a::tool_part("platform")->version == a::kPlatformVersion && a::tool_part("jdk")->version == a::kJdk);
    JAGE_CHECK(a::tool_part("platform-tools")->version == a::kPlatformTools && a::tool_part("platform")->shared_folder && a::tool_part("platform-tools")->shared_folder);
}

JAGE_TEST(platform_module, an_install_from_archives_verifies_updates_beside_and_prunes) {
    const Fixture fx("module-install");
    b::ModuleTable t;
    JAGE_CHECK(fx.table(t));
    std::vector<b::ModulePartReport> parts;
    std::string error;
    JAGE_CHECK(b::install_module(t, fx.options(), parts, error));
    JAGE_CHECK(parts.size() == 2 && parts[0].state == "installed" && parts[1].state == "installed" && parts[0].files == 2 && parts[1].files == 2);
    const std::string tool1 = p::join(fx.tools(), "fx/tool/1.0");
    b::ToolPartRecord r;
    JAGE_CHECK(b::read_tool_part(tool1, r, error) == b::ToolPartState::Installed && r.id == "tool" && r.version == "1.0" && r.files == 2);
    JAGE_CHECK(p::exists(p::join(fx.tools(), "fx/kit-2.1/Contents/Home/bin/java")) && !p::exists(p::join(fx.tools(), ".staging")));
    for (const b::PartState& s : b::part_states(t, fx.home, false)) JAGE_CHECK(s.state == "installed" && s.bytes > 0);
    // a second install finds both present and reads no archive and no licence source
    JAGE_CHECK(p::remove_file(p::join(fx.archives, "tool-1.0.zip")) && p::remove_file(p::join(fx.archives, "repository.xml")));
    JAGE_CHECK(b::install_module(t, fx.options(false), parts, error) && parts.size() == 2 && parts[0].state == "present");
    std::vector<b::Finding> findings;
    JAGE_CHECK(b::verify_module(t, fx.home, findings, error) && findings.size() == 2 && findings[0].id == "platform.android.part.tool");
    for (const b::Finding& f : findings) JAGE_CHECK(f.severity == b::Finding::Severity::Ok);
    j::Value needs;
    j::ParseError perr;
    std::string text;
    JAGE_CHECK(p::read_text(p::join(fx.tools(), "needs/" + std::string(jage::core::build_commit()) + ".json"), text) && j::parse(text, needs, perr));
    JAGE_CHECK(needs.find("format") != nullptr && needs.find("format")->as_string() == b::kToolNeedsFormat && needs.find("parts")->as_array().size() == 2);
    // a file added after the install is a warning; one that changed is an error the quick check of a build does not see
    JAGE_CHECK(p::write_text(p::join(tool1, "bin/.DS_Store"), "finder"));
    JAGE_CHECK(b::verify_module(t, fx.home, findings, error) && findings[0].severity == b::Finding::Severity::Warning && has(findings[0].summary, "verifies with 1 files more than its record"));
    JAGE_CHECK(p::remove_file(p::join(tool1, "bin/.DS_Store")));
    JAGE_CHECK(p::write_text(p::join(tool1, "bin/run"), "#!/bin/sh\nset -eu\necho changed run\n"));
    JAGE_CHECK(b::verify_module(t, fx.home, findings, error) && findings[0].severity == b::Finding::Severity::Error && has(findings[0].detail, "its record 2 of"));
    // an engine that pins tool 2.0 installs it beside 1.0
    b::ModuleTable t2;
    JAGE_CHECK(fx.table(t2, "2.0"));
    const std::vector<b::PartState> before = b::part_states(t2, fx.home, false);
    JAGE_CHECK(state_of(before, "tool") != nullptr && state_of(before, "tool")->state == "update" && state_of(before, "tool")->installed_version == "1.0" && state_of(before, "kit")->state == "installed");
    JAGE_CHECK(p::write_text(p::join(fx.archives, "repository.xml"), manifest(kLicenceXml)));
    JAGE_CHECK(b::install_module(t2, fx.options(), parts, error) && parts[0].state == "installed" && parts[1].state == "present");
    const std::string tool2 = p::join(fx.tools(), "fx/tool/2.0");
    JAGE_CHECK(p::is_directory(tool1) && p::is_directory(tool2));
    std::vector<std::string> removed;
    std::uint64_t bytes = 0;
    JAGE_CHECK(b::prune_modules(fx.home, true, removed, bytes, error) && removed.size() == 1 && removed[0] == tool1 && bytes > 0 && p::is_directory(tool1));
    JAGE_CHECK(b::prune_modules(fx.home, false, removed, bytes, error) && removed.size() == 1 && !p::exists(tool1) && p::is_directory(tool2));
    JAGE_CHECK(b::remove_module(t2, fx.home, {"tool"}, removed, error) && removed == std::vector<std::string>{"tool"} && !p::exists(tool2) && p::is_directory(p::join(fx.tools(), "fx/kit-2.1")));
}

// A part of one file is placed by its name, hash checked, and counted for no project: it installs by its id or with the module.
JAGE_TEST(platform_module, a_single_file_part_is_placed_as_checked_and_needed_only_on_request) {
    const Fixture fx("module-single-file");
    const std::string jar = "jar stand-in\n";
    JAGE_CHECK(p::write_text(p::join(fx.archives, "tool.jar"), jar));
    const j::Value archive(j::Object{{"host", j::Value("")}, {"url", j::Value("http://127.0.0.1:9/tool.jar")}, {"file", j::Value("tool.jar")}, {"sha256", j::Value(jage::core::sha256(std::string_view(jar)).hex())},
                                     {"size", j::Value(static_cast<std::uint64_t>(jar.size()))}, {"unpacked", j::Value(static_cast<std::uint64_t>(jar.size()))}, {"format", j::Value(b::kSingleFileFormat)},
                                     {"tools", j::Value(j::Array{j::Value("tool.jar")})}});
    const j::Value part(j::Object{{"id", j::Value("jar")}, {"title", j::Value("Fixture jar")}, {"version", j::Value("1.0")}, {"licence", j::Value("fixture-free")}, {"folder", j::Value("fx/jar/1.0")},
                                  {"on_request", j::Value(true)}, {"archives", j::Value(j::Array{archive})}});
    const j::Value licences(j::Array{j::Value(j::Object{{"id", j::Value("fixture-free")}, {"title", j::Value("Fixture free licence")}, {"terms_url", j::Value("https://example.invalid/free")}, {"accept", j::Value(false)}})});
    const j::Value module(j::Object{{"platform", j::Value("android")}, {"licences", licences}, {"parts", j::Value(j::Array{part})}});
    b::ModuleTable t;
    t.platform = "android";
    std::string error;
    JAGE_CHECK(t.read_pins(j::write(j::Value(j::Object{{"format", j::Value(b::kToolPinsFormat)}, {"version", j::Value(std::int64_t{1})}, {"modules", j::Value(j::Array{module})}})), error));
    JAGE_CHECK(t.parts.size() == 1 && t.parts[0].on_request);
    std::vector<b::PartState> states = b::part_states(t, fx.home, true);
    JAGE_CHECK(states.size() == 1 && states[0].state == "missing" && !states[0].needed && states[0].on_request && b::parts_without_asking(t, fx.home, true).empty());
    std::vector<b::ModulePartReport> parts;
    JAGE_CHECK(b::install_module(t, fx.options(false), parts, error) && parts.size() == 1 && parts[0].state == "installed" && parts[0].files == 1);
    std::string placed;
    JAGE_CHECK(p::read_text(p::join(fx.tools(), "fx/jar/1.0/tool.jar"), placed) && placed == jar && b::quick_check_part(fx.tools(), t.parts[0], error));
    states = b::part_states(t, fx.home, true);
    JAGE_CHECK(states[0].state == "installed");
    std::vector<b::Finding> findings;
    JAGE_CHECK(b::verify_module(t, fx.home, findings, error) && findings.size() == 1 && findings[0].severity == b::Finding::Severity::Ok);
    // another file of the same name is refused by its hash and leaves the installed part
    JAGE_CHECK(p::remove_directory(p::join(fx.tools(), "fx/jar/1.0")) && p::write_text(p::join(fx.archives, "tool.jar"), "jar stand-In\n"));
    JAGE_CHECK(!b::install_module(t, fx.options(false), parts, error) && has(error, "has the SHA-256") && !p::exists(p::join(fx.tools(), "fx/jar/1.0")));
}

JAGE_TEST(platform_module, an_archive_whose_version_key_size_or_hash_disagrees_is_refused_and_leaves_nothing) {
    const Fixture fx("module-refused");
    b::ModuleTable t;
    JAGE_CHECK(fx.table(t));
    // the archive says 0.9 where its pin says 1.0
    const Archive lying = tool_zip("1.0", "0.9");
    JAGE_CHECK(p::write_file(p::join(fx.archives, lying.file), lying.bytes));
    b::ModuleTable wrong_key;
    wrong_key.platform = "android";
    std::string error;
    JAGE_CHECK(wrong_key.read_pins(pins("1.0", lying, kit_tar()), error));
    std::vector<b::ModulePartReport> parts;
    JAGE_CHECK(!b::install_module(wrong_key, fx.options(), parts, error) && has(error, "says Pkg.Revision=0.9, the tool part needs 1.0"));
    JAGE_CHECK(!p::exists(p::join(fx.tools(), "fx/tool/1.0")) && !p::exists(p::join(fx.tools(), ".staging/tool-" + std::to_string(p::current_process_id()))));
    // the pinned archive of the table, against a file one byte longer and one with another byte
    std::vector<std::uint8_t> bytes = tool_zip("1.0", "1.0").bytes;
    bytes.push_back(0);
    JAGE_CHECK(p::write_file(p::join(fx.archives, "tool-1.0.zip"), bytes));
    JAGE_CHECK(!b::install_module(t, fx.options(), parts, error) && has(error, "bytes, the pin " + std::to_string(bytes.size() - 1)));
    bytes.pop_back();
    bytes[bytes.size() / 2] ^= 0xFF;
    JAGE_CHECK(p::write_file(p::join(fx.archives, "tool-1.0.zip"), bytes));
    JAGE_CHECK(!b::install_module(t, fx.options(), parts, error) && has(error, "has the SHA-256"));
    JAGE_CHECK(!p::exists(p::join(fx.tools(), "fx/tool/1.0")));
}

JAGE_TEST(platform_module, a_second_install_is_refused_with_the_holder_of_the_lock) {
    const Fixture fx("module-lock");
    b::ModuleTable t;
    JAGE_CHECK(fx.table(t));
    const std::string locks = p::join(fx.home, "locks");
    JAGE_CHECK(p::create_directories(locks));
    {
        p::FileLock holder;
        JAGE_CHECK(holder.acquire(p::join(locks, "module.lock")) && holder.write_note("installs the android module (process 4242)"));
        std::vector<b::ModulePartReport> parts;
        std::string error;
        JAGE_CHECK(!b::install_module(t, fx.options(), parts, error) && error == "another JAGE installs the android module (process 4242)");
        std::vector<std::string> removed;
        std::uint64_t bytes = 0;
        JAGE_CHECK(p::create_directories(fx.tools()) && !b::prune_modules(fx.home, false, removed, bytes, error) && has(error, "another JAGE installs the android module"));
    }
    std::vector<b::ModulePartReport> parts;
    std::string error;
    JAGE_CHECK(b::install_module(t, fx.options(), parts, error));
    // the holder's note while it ran
    std::string note;
    JAGE_CHECK(p::FileLock::read_note(p::join(locks, "module.lock"), note) && has(note, "installs the android module (process " + std::to_string(p::current_process_id()) + ")"));
}

JAGE_TEST(platform_module, files_a_newer_engine_wrote_are_left_as_they_are) {
    const Fixture fx("module-newer");
    b::ModuleTable t;
    JAGE_CHECK(fx.table(t));
    const std::string tool = p::join(fx.tools(), "fx/tool/1.0"), file = p::join(tool, std::string(b::kToolPartFile));
    JAGE_CHECK(p::create_directories(tool) && p::write_text(file, record("tool", "1.0", 2)));
    b::ToolPartRecord r;
    std::string error;
    JAGE_CHECK(b::read_tool_part(tool, r, error) == b::ToolPartState::Newer && has(error, "was written by a newer engine"));
    const std::vector<b::PartState> states = b::part_states(t, fx.home, true);
    JAGE_CHECK(state_of(states, "tool") != nullptr && state_of(states, "tool")->state == "external" && state_of(states, "kit")->state == "missing");
    std::vector<b::ModulePartReport> parts;
    JAGE_CHECK(b::install_module(t, fx.options(), parts, error) && parts[0].state == "kept" && parts[1].state == "installed");
    std::string text;
    JAGE_CHECK(p::read_text(file, text) && text == record("tool", "1.0", 2));
    // a licence record of a newer engine: asked again, the record unchanged
    const std::string licences = p::join(fx.tools(), "licences.json");
    const std::string newer = R"({"format": "jage-tool-licences", "version": 2, "licences": []})";
    JAGE_CHECK(p::write_text(licences, newer));
    std::vector<b::LicenceText> texts;
    JAGE_CHECK(b::module_licences(t, fx.home, fx.archives, texts, error) && texts.size() == 1 && !texts[0].accepted);
    std::vector<std::string> removed;
    JAGE_CHECK(p::remove_directory(tool));
    JAGE_CHECK(!b::install_module(t, fx.options(false), parts, error) && has(error, "--accept-licence fixture-licence="));
    JAGE_CHECK(b::install_module(t, fx.options(), parts, error) && p::read_text(licences, text) && text == newer);
    // a needs file a newer engine wrote: its own commit's stops prune, one of an engine no longer installed stays untouched
    const std::string own_needs = p::join(fx.tools(), "needs/" + std::string(jage::core::build_commit()) + ".json"), gone = p::join(fx.tools(), "needs/feedface.json");
    const std::string newer_needs = R"({"format": "jage-tool-needs", "version": 2, "commit": "feedface", "parts": []})";
    JAGE_CHECK(p::write_text(gone, newer_needs));
    std::uint64_t bytes = 0;
    JAGE_CHECK(b::prune_modules(fx.home, false, removed, bytes, error) && removed.empty() && p::read_text(gone, text) && text == newer_needs);
    JAGE_CHECK(p::write_text(own_needs, newer_needs));
    JAGE_CHECK(!b::prune_modules(fx.home, true, removed, bytes, error) && has(error, "was written by a newer engine: prune leaves the tool home as it is"));
}

JAGE_TEST(platform_module, a_build_takes_the_option_then_the_module_then_the_environment) {
    const jage::test::TempDir tmp("module-lookup");
    const std::string tools = tmp.child("tools");
    fabricate_android(tools);
    a::Tools found;
    std::string missing;
    JAGE_CHECK(a::find_tools("", "", tools, found, missing) && found.sdk_source == "module" && found.jdk_source == "module");
    JAGE_CHECK(found.sdk == p::join(tools, "android-sdk") && found.jdk == b::tool_part_root(tools, *a::tool_part("jdk"), b::tool_host()));
    const std::string sdk = p::join(tools, "android-sdk");
    const std::string jdk = found.jdk;
    JAGE_CHECK(a::find_tools(sdk, jdk, "", found, missing) && found.sdk_source == "option" && found.jdk_source == "option" && found.jdk == jdk);
    a::Ndk ndk;
    std::string error;
    JAGE_CHECK(a::find_ndk("", a::kNdk, tools, ndk, error) && ndk.source == "module" && ndk.root == p::join(sdk, "ndk/" + std::string(a::kNdk)));
    JAGE_CHECK(a::find_ndk(sdk, a::kNdk, "", ndk, error) && ndk.source == "option");
    // an NDK of another version than the module's is never the module's
    JAGE_CHECK(!a::find_ndk("", "29.0.1", tools, ndk, error) || ndk.source == "environment");
    // a part whose record is gone fails the quick check: the environment answers
    JAGE_CHECK(p::remove_file(p::join(b::tool_part_folder(tools, *a::tool_part("build-tools")), std::string(b::kToolPartFile))));
    if (a::find_tools("", "", tools, found, missing)) JAGE_CHECK(found.sdk_source == "environment" && found.jdk_source == "module");
    else JAGE_CHECK(has(missing, "jage engine module install android"));
    JAGE_CHECK(a::find_ndk("", a::kNdk, tools, ndk, error) && ndk.source == "module");
    // an installed part that fails the quick check is named with its repair
    JAGE_CHECK(p::write_text(p::join(b::tool_part_folder(tools, *a::tool_part("build-tools")), std::string(b::kToolPartFile)), record("build-tools", a::kBuildTools)));
    JAGE_CHECK(p::write_text(p::join(jdk, "release"), "JAVA_VERSION=\"1.0\"\n"));
    if (a::find_tools("", "", tools, found, missing)) JAGE_CHECK(found.sdk_source == "module" && found.jdk_source == "environment");
    else JAGE_CHECK(has(missing, "JAGE's own jdk part does not verify") && has(missing, "jage engine module verify android names its repair"));
}

JAGE_TEST(platform_module, prune_keeps_the_parts_the_running_engine_pins_when_no_needs_file_names_them) {
    const jage::test::TempDir tmp("module-prune-own");
    const std::string home = tmp.child("home"), tools = b::tool_home(home);
    fabricate_android(tools);
    const std::string stray = p::join(tools, "fx/old-tool");
    JAGE_CHECK(p::create_directories(stray) && p::write_text(p::join(stray, std::string(b::kToolPartFile)), record("tool", "0.1")));
    std::vector<std::string> removed;
    std::uint64_t bytes = 0;
    std::string error;
    JAGE_CHECK(b::prune_modules(home, false, removed, bytes, error) && removed == std::vector<std::string>{stray});
    for (const b::ToolPart& part : a::tool_parts()) JAGE_CHECK(p::exists(p::join(b::tool_part_folder(tools, part), std::string(b::kToolPartFile))));
}

JAGE_TEST(platform_module, a_newer_revision_in_a_shared_folder_serves_an_engine_that_pins_an_older_one) {
    const Fixture fx("module-shared", "1.1");
    const Archive tool11 = tool_zip("1.1", "1.1"), tool10 = tool_zip("1.0", "1.0"), kit = kit_tar();
    JAGE_CHECK(p::write_file(p::join(fx.archives, tool10.file), tool10.bytes));
    b::ModuleTable newer, older;
    newer.platform = older.platform = "android";
    std::string error;
    JAGE_CHECK(newer.read_pins(pins("1.1", tool11, kit, 64, true), error) && older.read_pins(pins("1.0", tool10, kit, 64, true), error));
    std::vector<b::ModulePartReport> parts;
    JAGE_CHECK(b::install_module(newer, fx.options(), parts, error) && parts[0].state == "installed" && parts[0].folder == p::join(fx.tools(), "fx/tool/shared"));
    // the engine that pins 1.0 builds with 1.1 and leaves it in place
    JAGE_CHECK(b::quick_check_part(fx.tools(), older.parts[0], error));
    JAGE_CHECK(state_text(b::part_states(older, fx.home, false), "tool") == "external 1.1");
    JAGE_CHECK(b::install_module(older, fx.options(false), parts, error) && parts[0].state == "kept" && parts[0].version == "1.1" && parts[1].state == "present");
    // an older revision in the folder serves no engine that pins a newer one
    std::vector<std::string> removed;
    JAGE_CHECK(b::remove_module(newer, fx.home, {"tool"}, removed, error) && b::install_module(older, fx.options(), parts, error) && parts[0].state == "installed");
    JAGE_CHECK(!b::quick_check_part(fx.tools(), newer.parts[0], error) && state_text(b::part_states(newer, fx.home, false), "tool") == "update 1.0");
}

JAGE_TEST(platform_module, an_install_that_needs_more_space_than_the_volume_has_is_refused_before_it_reads_an_archive) {
    const Fixture fx("module-space");
    const std::uint64_t huge = std::uint64_t{1} << 62;
    b::ModuleTable t;
    t.platform = "android";
    std::string error;
    JAGE_CHECK(t.read_pins(pins("1.0", tool_zip("1.0", "1.0"), kit_tar(), huge), error));
    std::vector<b::ModulePartReport> parts;
    JAGE_CHECK(!b::install_module(t, fx.options(), parts, error) && has(error, "needs " + std::to_string(huge + 64) + " bytes free for the 2 parts to install, its volume has"));
    JAGE_CHECK(!p::exists(p::join(fx.tools(), "fx")) && !p::exists(p::join(fx.tools(), ".staging")));
}

JAGE_TEST(platform_module, pins_without_a_hash_or_size_or_with_a_path_that_leaves_the_tool_home_are_refused) {
    const std::string good = pins("1.0", tool_zip("1.0", "1.0"), kit_tar());
    const auto refused = [&](const std::function<void(j::Value&, j::Value&)>& change, std::string_view why) {
        j::Value doc;
        j::ParseError perr;
        if (!j::parse(good, doc, perr)) return false;
        j::Value& part = doc.find("modules")->as_array()[0].find("parts")->as_array()[0];
        change(part, part.find("archives")->as_array()[0]);
        b::ModuleTable t;
        t.platform = "android";
        std::string error;
        return !t.read_pins(j::write(doc), error) && has(error, why);
    };
    JAGE_CHECK(refused([](j::Value&, j::Value& x) { (void)x.erase("sha256"); }, "has no SHA-256 of 64 lowercase hex digits"));
    JAGE_CHECK(refused([](j::Value&, j::Value& x) { x.set("sha256", j::Value(std::string(64, 'g'))); }, "has no SHA-256 of 64 lowercase hex digits"));
    JAGE_CHECK(refused([](j::Value&, j::Value& x) { (void)x.erase("size"); }, "has no size"));
    JAGE_CHECK(refused([](j::Value&, j::Value& x) { x.set("file", j::Value("../tool-1.0.zip")); }, "names no plain file"));
    JAGE_CHECK(refused([](j::Value&, j::Value& x) { x.set("home_subpath", j::Value("../..")); }, "which leaves its folder"));
    JAGE_CHECK(refused([](j::Value&, j::Value& x) { x.set("tools", j::Value(j::Array{j::Value("../../bin/sh")})); }, "which leaves its folder"));
    JAGE_CHECK(refused([](j::Value& part, j::Value&) { part.set("folder", j::Value("../outside")); }, "which is no folder below the tool home"));
    JAGE_CHECK(refused([](j::Value& part, j::Value&) { part.set("folder", j::Value("/abs/tool")); }, "which is no folder below the tool home"));
    JAGE_CHECK(refused([](j::Value& part, j::Value&) { part.set("version", j::Value("")); }, "has no id or version"));
    b::ModuleTable t;
    t.platform = "android";
    std::string error;
    JAGE_CHECK(t.read_pins(good, error));
}

JAGE_TEST(platform_module, a_jage_outside_a_build_tree_never_reads_the_tests_pins) {
    const jage::test::TempDir tmp("module-pins-lock");
    const std::string file = tmp.child("pins.json");
    const std::vector<std::pair<std::string, std::string>> env{{"JAGE_TOOL_PINS", file}};
    const std::string_view args[] = {"tool-pins"};
    const auto copy_run = [&](const std::string& src, const std::string& dst) {
        std::vector<std::uint8_t> exe;
        JAGE_CHECK(p::create_directories(std::string(p::parent_path(dst))) && p::read_file(src, exe) && p::write_file(dst, exe) && p::set_executable(dst));
        p::ProcessResult r;
        JAGE_CHECK(p::run_process(p::ProgramClass::Engine, dst, args, r, {}, env) && r.exit_code == 0);
        return r.stdout_text;
    };
#if defined(_WIN32)
    const std::string rel = "bin/jage.exe";
#else
    const std::string rel = "bin/jage";
#endif
    // a build-tree binary reads JAGE_TOOL_PINS even outside any folder holding CMakeCache.txt
    const std::string dev_out = copy_run(JAGE_STANDIN_ENGINE, tmp.child("dev/" + rel));
    JAGE_CHECK(has(dev_out, file));
    // non-build-tree binaries (unkeyed and keyed) ignore JAGE_TOOL_PINS even below a folder holding CMakeCache.txt
    JAGE_CHECK(p::create_directories(tmp.child("under-cache")) && p::write_text(tmp.child("under-cache/CMakeCache.txt"), "# not a build-tree binary\n"));
    const std::string shipped_out = copy_run(JAGE_STANDIN_ENGINE_SHIPPED, tmp.child("under-cache/shipped/" + rel));
    JAGE_CHECK(shipped_out.find_first_not_of("\r\n") == std::string::npos);
    const std::string keyed_out = copy_run(JAGE_STANDIN_ENGINE_KEYED, tmp.child("under-cache/keyed/" + rel));
    JAGE_CHECK(keyed_out.find_first_not_of("\r\n") == std::string::npos);
}

#if !defined(_WIN32)
JAGE_TEST(platform_module, a_link_in_a_part_counts_as_a_file_without_its_targets_bytes) {
    const Fixture fx("module-link");
    const std::vector<std::uint8_t> release = archive_fixture::bytes_of("JAVA_VERSION=\"2.1\"\n"), java = archive_fixture::bytes_of(std::string(4096, 'j'));
    const Archive kit{"kit-2.1.tar.gz", archive_fixture::tar_gz_of({{"jdk/Contents/Home/release", '0', release, ""}, {"jdk/Contents/Home/bin/java", '0', java, ""},
                                                                    {"jdk/Contents/Home/bin/javaw", '2', {}, "java"}})};
    JAGE_CHECK(p::write_file(p::join(fx.archives, kit.file), kit.bytes));
    b::ModuleTable t;
    t.platform = "android";
    std::string error;
    JAGE_CHECK(t.read_pins(pins("1.0", tool_zip("1.0", "1.0"), kit), error));
    std::vector<b::ModulePartReport> parts;
    JAGE_CHECK(b::install_module(t, fx.options(), parts, error) && parts.size() == 2 && parts[1].files == 3 && parts[1].bytes == release.size() + java.size());
    std::vector<b::Finding> findings;
    JAGE_CHECK(b::verify_module(t, fx.home, findings, error) && findings.size() == 2 && findings[1].severity == b::Finding::Severity::Ok);
}
#endif

JAGE_TEST(platform_module, a_fix_installs_the_missing_parts_only_with_their_licence_on_record_and_refuses_what_it_cannot_run) {
    const Fixture fx("module-fix");
    const package_fixture::EnvVar pins("JAGE_TOOL_PINS", fx.pins_file), android("ANDROID_HOME", "");
    const b::PlatformModule* m = b::find_platform_module("android");
    JAGE_CHECK(m != nullptr);
    if (m == nullptr) return;
    b::ModuleTable t;
    JAGE_CHECK(fx.table(t));
    std::vector<b::ModulePartReport> parts;
    std::vector<std::string> removed;
    std::string error, done, finding = "tools";
    std::vector<b::Finding> out, after;
    const b::ModuleFix with{fx.home, {}, fx.archives, nullptr};
    const auto tools_finding = [&] {
        out.clear();
        m->check(fx.home, {}, out);
        const auto it = std::find_if(out.begin(), out.end(), [](const b::Finding& f) { return f.id == "tools"; });
        return it == out.end() ? b::Finding{} : *it;
    };
    // kit asks no acceptance: installed alone, the missing tool's licence was never accepted, so nothing runs without asking
    b::ModuleInstallOptions kit_only = fx.options(false);
    kit_only.parts = {"kit"};
    JAGE_CHECK(b::install_module(t, kit_only, parts, error));
    JAGE_CHECK(b::parts_without_asking(t, fx.home, true).empty() && !tools_finding().runnable);
    JAGE_CHECK(!b::run_module_fix(*m, with, finding, done, after, error) && finding == "platform.android.tools" && has(error, "platform.android.tools has no fix jage runs: jage engine module install android installs them"));
    // once accepted and installed, a part that goes missing again is installed by the fix without a new acceptance
    JAGE_CHECK(b::install_module(t, fx.options(), parts, error) && b::remove_module(t, fx.home, {"tool"}, removed, error));
    JAGE_CHECK(b::parts_without_asking(t, fx.home, true) == std::vector<std::string>{"tool"});
    const b::Finding tools = tools_finding();
    JAGE_CHECK(tools.severity == b::Finding::Severity::Error && tools.runnable && tools.fix == "jage engine module install android --part tool");
    finding = "platform.android.tools";
    JAGE_CHECK(b::run_module_fix(*m, with, finding, done, after, error) && finding == "platform.android.tools" && done == "the android module's tool 1.0 installed");
    if (!error.empty()) std::printf("    %s\n", error.c_str());
    JAGE_CHECK(p::exists(p::join(fx.tools(), "fx/tool/1.0/bin/run")) && !after.empty() && after[0].id == "platform.android.tools" && !after[0].runnable);
    // a finding this machine does not have, and a module's finding of the default fix
    finding = "nope";
    JAGE_CHECK(!b::run_module_fix(*m, with, finding, done, after, error) && has(error, "this machine has no finding platform.android.nope now; the android module reports: tools"));
    JAGE_CHECK(!m->fix(with, "nope", done, error) && error == "the android module runs no fix for nope");
    // another module's full id is that module's, named
    finding = "platform.ios.metal-toolchain";
    JAGE_CHECK(!b::run_module_fix(*m, with, finding, done, after, error) &&
               error == "platform.ios.metal-toolchain is a finding of the ios module, not of the android module: jage engine module fix ios --finding platform.ios.metal-toolchain");
    // the command: a refusal is the last line and exits 1, a progress run ends with the result's record
    const std::vector<std::pair<std::string, std::string>> env{{"JAGE_EXPORT_HOME", fx.home}, {"JAGE_TOOL_PINS", fx.pins_file}, {"ANDROID_HOME", ""}};
    p::ProcessResult r = package_fixture::cli({"engine", "module", "fix", "android", "--finding", "tools", "--json"}, env);
    JAGE_CHECK(r.exit_code == 1 && has(r.stdout_text, "has no fix jage runs"));
    JAGE_CHECK(b::remove_module(t, fx.home, {"kit"}, removed, error));
    r = package_fixture::cli({"engine", "module", "fix", "android", "--finding", "tools", "--archives", fx.archives, "--progress"}, env);
    const std::size_t last = r.stdout_text.rfind("{\"ok\"");
    JAGE_CHECK(r.exit_code == 0 && last != std::string::npos && has(r.stdout_text.substr(last), "\"done\":\"the android module's kit 2.1 installed\""));
    if (r.exit_code != 0) std::printf("    %s\n", r.stdout_text.c_str());
    r = package_fixture::cli({"engine", "module", "fix", "android"}, env);
    JAGE_CHECK(r.exit_code == 2 && has(r.stdout_text, "module fix takes --finding <id>"));
}

// Removing, updating or pruning platform-tools stops its adb server through the module's own adb before touching the folder.
JAGE_TEST(platform_module, platform_tools_remove_update_and_prune_stop_adb_server_before_touching_folder) {
    const jage::test::TempDir tmp("module-adb-stop", false);
    const std::string home = tmp.child("home"), archives = tmp.child("archives"), server = tmp.child("server"), other_server = tmp.child("other-server"), calls = tmp.child("calls.txt");
    JAGE_CHECK(p::create_directories(home) && p::create_directories(archives) && p::create_directories(server) && p::create_directories(other_server));
    std::vector<std::uint8_t> standin_bytes;
    JAGE_CHECK(p::read_file(JAGE_STANDIN_ADB, standin_bytes));
    const std::string adb_name = b::host_platform() == "windows" ? "adb.exe" : "adb";

    const auto make_archive = [&](std::string_view version) {
        Archive a{"platform-tools-" + std::string(version) + ".zip",
                  archive_fixture::zip_of({{"platform-tools/source.properties", archive_fixture::bytes_of("Pkg.Revision=" + std::string(version) + "\n")},
                                           {"platform-tools/" + adb_name, standin_bytes, 0100755}})};
        JAGE_CHECK(p::write_file(p::join(archives, a.file), a.bytes));
        return a;
    };
    const auto make_table = [&](std::string_view version, const Archive& a, std::string_view folder, b::ModuleTable& out) {
        const j::Value part(j::Object{{"id", j::Value("platform-tools")}, {"title", j::Value("Android SDK platform-tools (adb)")}, {"version", j::Value(version)},
                                      {"licence", j::Value("fixture-free")}, {"folder", j::Value(folder)}, {"shared_folder", j::Value(true)},
                                      {"archives", j::Value(j::Array{archive_json(a, "zip", "", adb_name, standin_bytes.size() + 64)})},
                                      {"version_keys", j::Value(j::Array{j::Value(j::Object{{"file", j::Value("source.properties")}, {"key", j::Value("Pkg.Revision")}, {"value", j::Value(version)}})})}});
        const j::Value licences(j::Array{j::Value(j::Object{{"id", j::Value("fixture-free")}, {"title", j::Value("Free")}, {"terms_url", j::Value("https://example.invalid/free")}, {"accept", j::Value(false)}})});
        const j::Value doc(j::Object{{"format", j::Value("jage-tool-pins")}, {"version", j::Value(1)}, {"modules", j::Value(j::Array{j::Value(j::Object{{"platform", j::Value("android")}, {"licence_source", j::Value("http://127.0.0.1:9/repository.xml")}, {"licences", licences}, {"parts", j::Value(j::Array{part})}})})}});
        out.platform = "android";
        std::string err;
        return out.read_pins(j::write(doc), err);
    };
    const auto server_pid_in = [](const std::string& dir) -> std::uint32_t {
        std::string text;
        if (!p::read_text(p::join(dir, "server.pid"), text) || !text.ends_with('\n')) return 0;
        const auto pid = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
        return pid != 0 && p::process_alive(pid) ? pid : 0;
    };
    const auto server_pid = [&]() -> std::uint32_t { return server_pid_in(server); };
    struct ServerGuard {
        std::vector<std::string> dirs;
        ~ServerGuard() {
            for (const std::string& dir : dirs) {
                (void)p::write_text(p::join(dir, "stop"), "stop");
                const jage::test::HangDeadline wait(10);
                while (wait.open()) {
                    std::string text;
                    if (!p::read_text(p::join(dir, "server.pid"), text) || !text.ends_with('\n')) break;
                    const auto pid = static_cast<std::uint32_t>(std::strtoul(text.c_str(), nullptr, 10));
                    if (pid == 0 || !p::process_alive(pid)) break;
                    p::sleep_ns(50'000'000);
                }
            }
        }
    } guard{{server, other_server}};
    const auto start_server_from = [&](const std::string& adb, const std::string& srv_dir) {
        b::ToolRun run;
        b::ToolOptions opts;
        opts.server_start = true;
        opts.environment = {{"JAGE_STANDIN_ADB_TRANSCRIPT", JAGE_ADB_TRANSCRIPT}, {"JAGE_STANDIN_ADB_SCENARIO", "devices"},
                            {"JAGE_STANDIN_ADB_SERVER", srv_dir}, {"JAGE_STANDIN_ADB_CALLS", calls}};
        std::string err;
        const std::string args[] = {"start-server"};
        return b::run_tool(p::ProgramClass::Toolchain, adb, args, 10, run, err, opts) && run.exit_code == 0;
    };

    const package_fixture::EnvVar env_server("JAGE_STANDIN_ADB_SERVER", server);
    const package_fixture::EnvVar env_calls("JAGE_STANDIN_ADB_CALLS", calls);
    const Archive v1 = make_archive("1.0.0"), v2 = make_archive("2.0.0");
    b::ModuleTable t1, t2;
    JAGE_CHECK(make_table("1.0.0", v1, "android-sdk/platform-tools", t1) && make_table("2.0.0", v2, "android-sdk/platform-tools", t2));
    b::ModuleInstallOptions opts;
    opts.home = home;
    opts.archives = archives;
    std::vector<b::ModulePartReport> parts;
    std::string error;
    JAGE_CHECK(b::install_module(t1, opts, parts, error));
    const std::string installed_adb = p::join(p::join(b::tool_home(home), "android-sdk/platform-tools"), adb_name);
    JAGE_CHECK(p::exists(installed_adb));

    // 1. Update of platform-tools stops the running adb server before replacing the folder
    JAGE_CHECK(start_server_from(installed_adb, server));
    const std::uint32_t pid1 = server_pid();
    JAGE_CHECK(pid1 != 0);
    parts.clear();
    JAGE_CHECK(b::install_module(t2, opts, parts, error) && !parts.empty() && parts[0].state == "installed");
    JAGE_CHECK(server_pid() == 0 && !p::process_alive(pid1));
    std::string call_log;
    JAGE_CHECK(p::read_text(calls, call_log) && has(call_log, "kill-server"));

    // 2. Remove of platform-tools stops the running adb server before deleting the folder
    JAGE_CHECK(start_server_from(installed_adb, server));
    const std::uint32_t pid2 = server_pid();
    JAGE_CHECK(pid2 != 0 && pid2 != pid1);
    std::vector<std::string> removed;
    JAGE_CHECK(b::remove_module(t2, home, {"platform-tools"}, removed, error) && removed == std::vector<std::string>{"platform-tools"});
    JAGE_CHECK(server_pid() == 0 && !p::process_alive(pid2) && !p::exists(installed_adb));

    // 3. Prune of an unused platform-tools folder keeps the server on dry-run and stops it on real prune
    b::ModuleTable t_old;
    JAGE_CHECK(make_table("1.0.0", v1, "android-sdk/platform-tools-old", t_old));
    parts.clear();
    JAGE_CHECK(b::install_module(t_old, opts, parts, error));
    std::vector<b::Finding> findings;
    JAGE_CHECK(b::verify_module(t2, home, findings, error));  // refreshes needs/<commit>.json to t2 so platform-tools-old is unused
    const std::string old_adb = p::join(p::join(b::tool_home(home), "android-sdk/platform-tools-old"), adb_name);
    JAGE_CHECK(start_server_from(old_adb, server));
    const std::uint32_t pid3 = server_pid();
    JAGE_CHECK(pid3 != 0);
    std::uint64_t bytes = 0;
    JAGE_CHECK(b::prune_modules(home, true, removed, bytes, error) && removed.size() == 1 && server_pid() == pid3);
    JAGE_CHECK(b::prune_modules(home, false, removed, bytes, error) && removed.size() == 1 && server_pid() == 0 && !p::process_alive(pid3) && !p::exists(old_adb));

    // 4. Pruning an unused platform-tools folder does not kill an adb server running from another folder
    const std::string other_dir = tmp.child("other-sdk");
    const std::string other_adb = p::join(other_dir, adb_name);
    JAGE_CHECK(p::create_directories(other_dir) && p::write_file(other_adb, standin_bytes));
    JAGE_CHECK(p::set_executable(other_adb));
    JAGE_CHECK(start_server_from(other_adb, other_server));
    const std::uint32_t foreign_pid = server_pid_in(other_server);
    JAGE_CHECK(foreign_pid != 0);
    parts.clear();
    JAGE_CHECK(b::install_module(t_old, opts, parts, error));
    JAGE_CHECK(b::verify_module(t2, home, findings, error));
    (void)p::remove_file(calls);
    removed.clear();
    JAGE_CHECK(b::prune_modules(home, false, removed, bytes, error) && removed.size() == 1 && !p::exists(old_adb));
    JAGE_CHECK(server_pid_in(other_server) == foreign_pid && p::process_alive(foreign_pid));
    call_log.clear();
    (void)p::read_text(calls, call_log);
    JAGE_CHECK(!has(call_log, "kill-server"));
}
