// An engine that carries the key of one build (JAGE_ENGINE_BUILD_KEY, manual 01) takes the manifest of the folder it runs from and nothing else signed with that key.
// This program is that engine: it packs a folder, puts the signed manifest into it and starts its own copy there.
#include <algorithm>
#include <cstdio>
#include <string>
#include <vector>

#include "package_internal.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/version.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"

namespace b = jage::build;
namespace p = jage::platform;

namespace {

#if defined(_WIN32)
constexpr const char* kProgram = "bin/jage.exe";
#else
constexpr const char* kProgram = "bin/jage";
#endif

int failures = 0;
void expect(bool ok, const char* what, const std::string& said = {}) {
    std::printf("%s: %s%s%s\n", what, ok ? "as expected" : "unexpected", said.empty() ? "" : ", ", said.c_str());
    failures += ok ? 0 : 1;
}

bool copy(const std::string& from, const std::string& to) {
    std::vector<std::uint8_t> bytes;
    return p::read_file(from, bytes) && p::create_directories(p::parent_path(to)) && p::write_file(to, bytes) && (!to.ends_with(kProgram) || p::set_executable(to));
}

// starts the copy of this program in the folder: whether it answers `code`, and what it said
bool answers(const std::string& engine, int code, std::string& said) {
    const std::string_view args[] = {"inside"};
    p::ProcessResult r;
    const bool ran = p::run_process(p::ProgramClass::Engine, p::join(engine, kProgram), args, r);
    said = r.stdout_text + r.stderr_text;
    return ran && r.exit_code == code;
}

int inside() {
    b::InstalledEngine x;
    std::vector<std::string> mismatches;
    bool packaged = false;
    std::string error;
    const bool ok = b::verify_running_engine(x, mismatches, packaged, error) && packaged && x.signing == "build" && mismatches.empty();
    std::printf("%s\n", error.c_str());
    return ok ? 0 : 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "inside") return inside();
    const p::ScopedTempDir scratch("build-key", false);
    const std::string engine = p::join(scratch.path(), "engine"), archive = p::join(scratch.path(), "engine.jageexport"), home = p::join(scratch.path(), "home");
    const std::string system(jage::core::build_platform()), host = system.substr(0, system.find('-'));
    std::string error;
    expect(copy(p::executable_path(), p::join(engine, kProgram)) && p::create_directories(p::join(engine, "share/jage")) &&
               p::write_text(p::join(engine, std::string(b::kEngineIdentity)), R"({"format": "jage-engine", "version": ")" + b::engine_version_name() + R"(", "commit": ")" + b::engine_commit_name() +
                                                                                   R"(", "platform": ")" + host + R"(", "system": ")" + system + "\", \"profile\": \"editor\"}\n"),
           "the folder of an engine");
    b::EnginePackOptions po;
    po.root = engine;
    po.out = archive;
    po.signing_key = std::string(64, '1');
    b::ExportPackResult packed;
    expect(b::pack_engine(po, packed, error) && packed.signing == "build", "the key of this build packs this engine", error);
    po.out.clear();
    po.feed = p::join(scratch.path(), "feed");
    expect(!b::pack_engine(po, packed, error), "and no feed", error);

    b::ZipTree tree;
    for (const std::string_view name : {b::kArchiveNames.manifest, b::kArchiveNames.signature}) {
        std::vector<std::uint8_t> bytes;
        expect(tree.open(archive, "", error) && tree.read(std::string(name), bytes) && p::write_file(p::join(engine, name), bytes), "the signed manifest in the folder", error);
    }
    std::string said;
    expect(answers(engine, 0, said), "the engine takes the folder it runs from", said);

    // the same engine with the same key and commit, outside that folder
    b::InstalledEngine x;
    std::vector<std::string> mismatches;
    expect(!b::verify_engine_folder(engine, b::engine_commit_name(), x, mismatches, error), "another folder of that key", error);
    expect(!b::verify_engine_archive(archive, x, mismatches, error), "an engine package of that key", error);
    b::EngineInstallOptions io;
    io.from = archive;
    io.home = home;
    expect(!b::install_engine(io, x, error) && !p::exists(p::join(home, b::engine_commit_name())), "an install of it", error);
    // the two checks every export package, project package and feed index goes through
    std::string text, signature, signing;
    expect(b::detail::read_installed_manifest(engine, text, signature), "the manifest and its signature");
    b::ExportManifest m;
    expect(!b::detail::read_signed_manifest(text, signature, {}, home, m, signing, error), "an export package of that key", error);
    const std::string signatures[] = {signature};
    b::ExportKey key;
    expect(!b::detail::verify_manifest_signature(b::kKindPackage, text, signature, {}, home, key, error), "a project package of that key", error);
    for (const std::string_view kind : {b::kKindExport, b::kKindPackage})
        expect(!b::detail::verify_index_signature(kind, text, signatures, {}, home, "the feed's index", key, error), "a feed of that key", error);

    // a changed file of its own folder
    expect(p::write_text(p::join(engine, "share/jage/more.txt"), "more\n"), "a file nobody listed");
    expect(answers(engine, 1, said), "the engine refuses its changed folder", said);
    return failures == 0 ? 0 : 1;
}
