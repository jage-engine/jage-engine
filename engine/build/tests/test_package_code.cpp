#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>
#include "listed_build.hpp"
#include "package_fixture.hpp"
#include "jage/assets/packages.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/build/package_archive.hpp"
#include "jage/build/package_resolve.hpp"
#include "jage/core/json.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/scene/project.hpp"
#include "jage/test/test.hpp"

namespace {
namespace b = jage::build;
namespace p = jage::platform;
namespace j = jage::core::json;
namespace pf = package_fixture;

constexpr std::string_view kEngineProps = "<Project><Import Project=\"$(JageCSharpDir)Directory.Build.props\" /></Project>\n";
constexpr std::string_view kOwnBuildRoot = "<Project><PropertyGroup><JageBuildRoot Condition=\"'$(JageBuildRoot)' == ''\">$(MSBuildThisFileDirectory)build</JageBuildRoot></PropertyGroup>"
                                            "<Import Project=\"$(JageCSharpDir)Directory.Build.props\" /></Project>\n";
constexpr std::string_view kOnSurface = "<Project Sdk=\"Microsoft.NET.Sdk\"><Import Project=\"$(JageCSharpDir)Jage.Game.targets\" /></Project>\n";

std::string text_of(const std::string& file) {
    std::string text;
    return p::read_text(file, text) ? text : std::string();
}
// A member of the one JSON object a command printed on stdout.
std::string member(const p::ProcessResult& r, std::string_view key) {
    j::Value v;
    j::ParseError e;
    if (!j::parse(r.stdout_text, v, e)) return {};
    const j::Value* x = v.find(key);
    return x == nullptr ? std::string() : x->type() == j::Type::Bool ? (x->as_bool() ? "true" : "false") : x->type() == j::Type::String ? x->as_string() : std::string();
}
// Sf.Closed.dll built from `source`, its output kept in the folder's own build root.
bool closed_assembly(const std::string& closed, std::string_view source, std::vector<std::uint8_t>& il) {
    if (!pf::write(p::join(closed, "Directory.Build.props"), kOwnBuildRoot) || !pf::write(p::join(closed, "Secret.cs"), source) ||
        !pf::write(p::join(closed, "Closed.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\"><PropertyGroup><AssemblyName>Sf.Closed</AssemblyName></PropertyGroup>"
                                                     "<Import Project=\"$(JageCSharpDir)Jage.Game.targets\" /></Project>\n"))
        return false;
    const p::ProcessResult r = pf::cli({"script", "build", "--csproj", p::join(closed, "Closed.csproj")}, {});
    il.clear();
    return r.exit_code == 0 && p::read_file(member(r, "assembly"), il) && !il.empty();
}
// A file of a store entry replaced, as an edit there would.
bool replace_stored(const std::string& file, const std::vector<std::uint8_t>& bytes) { return p::set_owner_only(file) && p::write_file(file, bytes); }
bool ran(const p::ProcessResult& r, int exit_code) {
    if (r.exit_code == exit_code) return true;
    std::printf("    exit %d, expected %d:\n%s\n%s\n", r.exit_code, exit_code, r.stdout_text.c_str(), r.stderr_text.c_str());
    return false;
}
}  // namespace

// A game compiles against kit (a path package reached through a link) whose project needs sf-core, a feed package of the store with a project
// and a built assembly; kit's tests run first in a fresh cache and leave the game's build to itself (manual 45, "C# of a package").
JAGE_TEST(package_code, a_package_compiles_against_its_own_dependency) {
    const jage::test::TempDir temp("package-code", false);
    const std::string dir = temp.path(), feed = p::join(dir, "feed"), game = p::join(dir, "game");
    const pf::EnvVar home_var("JAGE_EXPORT_HOME", p::join(dir, "home")), store_var("JAGE_PACKAGES_DIR", p::join(dir, "store"));

    const std::string closed = p::join(dir, "closed");
    std::vector<std::uint8_t> il;
    JAGE_CHECK(closed_assembly(closed, "namespace Sf.Closed; public static class Secret { public static int Value() => 7; }\n", il));
    JAGE_CHECK(!p::exists(p::join(dir, "build")) && p::exists(p::join(closed, "build")));

    const std::string core = p::join(dir, "src/sf-core");
    JAGE_CHECK(pf::write(p::join(core, "package.json"), R"({"name":"sf-core","version":"1.0.0","licence":"MIT","prefix":"core","project":"source/Core.csproj",)"
                                                        R"("assemblies":["lib/Sf.Closed.dll"],"assets":"assets","engine":{"compatible":{"from":"0.0.0-0","below":"999.0.0"}}})"));
    JAGE_CHECK(pf::write(p::join(core, "Directory.Build.props"), kEngineProps) && pf::write(p::join(core, "source/Core.csproj"), kOnSurface));
    JAGE_CHECK(pf::write(p::join(core, "source/Core.cs"), "namespace SfCore; public static class Core { public static int Value() => Sf.Closed.Secret.Value() + 1; }\n"));
    JAGE_CHECK(p::create_directories(p::join(core, "lib")) && p::write_file(p::join(core, "lib/Sf.Closed.dll"), il));
    JAGE_CHECK(pf::write(p::join(core, "assets/note.txt"), "core note"));
    b::PackagePackOptions o;
    o.folder = core;
    o.out = p::join(dir, "sf-core-1.0.0" + std::string(b::kArchiveNames.package_ending));
    o.signing_key = pf::development_seed("public");
    b::PackagePackResult packed;
    std::string error;
    JAGE_CHECK(b::pack_package(o, packed, error));
    JAGE_CHECK(pf::publish(feed, {o.out}, p::join(dir, "home")));

    const std::string kit = p::join(dir, "kit");
    JAGE_CHECK(pf::write(p::join(kit, "package.json"), R"({"name":"kit","version":"1.0.0","licence":"MIT","project":"source/Kit.csproj","tests":"tests/Kit.Tests.csproj",)"
                                                       R"("dependencies":[{"name":"sf-core","range":{"from":"1.0.0","below":"2.0.0"}}]})"));
    JAGE_CHECK(pf::write(p::join(kit, "Directory.Build.props"), kEngineProps) && pf::write(p::join(kit, "source/Kit.csproj"), kOnSurface));
    JAGE_CHECK(pf::write(p::join(kit, "source/Kit.cs"), "namespace Kit; public static class Values { public static int Sum() => SfCore.Core.Value() + Sf.Closed.Secret.Value(); }\n"));
    JAGE_CHECK(pf::write(p::join(kit, "tests/Kit.Tests.csproj"), "<Project Sdk=\"Microsoft.NET.Sdk\"><PropertyGroup><JageTesting>true</JageTesting></PropertyGroup>"
                                                                 "<ItemGroup><ProjectReference Include=\"../source/Kit.csproj\" /></ItemGroup>"
                                                                 "<Import Project=\"$(JageCSharpDir)Jage.Game.targets\" /></Project>\n"));
    JAGE_CHECK(pf::write(p::join(kit, "tests/KitTests.cs"), "using Jage;\nusing Jage.Testing;\nnamespace Kit.Tests;\npublic class KitTests\n{\n"
                                                            "    [Test] public void ItsDependencyAndTheBuiltAssemblyAnswer() => Expect.Equal(15, Values.Sum());\n"
                                                            "    [Test] public void TheTransitivePackagesAssetReads() => Expect.Equal(\"core note\", Assets.Text(Assets.FindPath(\"core/note.txt\")));\n}\n"));

    JAGE_CHECK(jage::scene::Project::create(game, "Game", error));
    JAGE_CHECK(p::create_directories(p::join(game, "packages")) && p::create_directory_link(kit, p::join(game, "packages/kit")));
    JAGE_CHECK(pf::write(p::join(game, "source/Uses.cs"), "namespace Game; public static class Uses { public static int Value() => Kit.Values.Sum() + Sf.Closed.Secret.Value(); }\n"));
    const std::vector<std::string_view> add = {"add", "packages/kit", "--from", feed, "--project", game};
    JAGE_CHECK(b::package_command(add) == 0);
    const std::string props = text_of(p::join(game, "cache/code/Jage.Packages.props"));
    JAGE_CHECK(pf::has(props, "<Reference Include=\"Sf.Closed\"><HintPath>$(JagePackageStore)/sf-core/1.0.0+"));
    JAGE_CHECK(pf::has(props, "/source/Core.csproj\" />") && pf::has(props, "<_JagePackageTests"));

    // a package's tests as the first build of the project, through the link the lock names, and warm after it
    const std::string game_dll = p::join(game, "cache/code/csharp/out/Game/Release/net10.0/Game.dll");
    const p::ProcessResult first = pf::cli({"script", "test", "--project", game, "--package", "kit"}, {});
    JAGE_CHECK(ran(first, 0) && pf::has(first.stdout_text, "tests: 2 passed, 0 failed"));
    JAGE_CHECK(!p::exists(game_dll) && !p::exists(p::join(game, "cache/code/game.stamp")));
    const p::ProcessResult package_warm = pf::cli({"script", "build", "--project", game, "--package", "kit"}, {});
    JAGE_CHECK(ran(package_warm, 0) && member(package_warm, "built") == "false" && member(package_warm, "assembly").empty() && !member(package_warm, "tests").empty());

    const p::ProcessResult cold = pf::cli({"script", "build", "--project", game}, {});
    JAGE_CHECK(ran(cold, 0) && member(cold, "built") == "true" && member(cold, "sources").size() == 64);
    const p::ProcessResult warm = pf::cli({"script", "build", "--project", game}, {});
    JAGE_CHECK(ran(warm, 0) && member(warm, "built") == "false");
    // switching targets keeps each one warm: its compile lists and stamp are its own
    const p::ProcessResult switched = pf::cli({"script", "build", "--project", game, "--package", "kit"}, {});
    JAGE_CHECK(ran(switched, 0) && member(switched, "built") == "false");

    // the game edited, a package's tests run, and the game's next build still compiles it with a sources hash
    JAGE_CHECK(pf::write(p::join(game, "source/Uses.cs"), "namespace Game; public static class Uses { public static int Value() => Kit.Values.Sum() + Sf.Closed.Secret.Value() + 1; }\n"));
    const p::ProcessResult between = pf::cli({"script", "test", "--project", game, "--package", "kit"}, {});
    JAGE_CHECK(ran(between, 0) && pf::has(between.stdout_text, "tests: 2 passed, 0 failed"));
    const p::ProcessResult edited = pf::cli({"script", "build", "--project", game}, {});
    JAGE_CHECK(ran(edited, 0) && member(edited, "built") == "true" && member(edited, "sources").size() == 64);

    // what the NativeAOT wrapper and an IL server take: the package assemblies copied beside the game's and named in its .deps.json
    std::vector<std::string> dependencies;
    b::game_dependencies(member(edited, "assembly"), dependencies);
    for (const std::string_view name : {"Kit.dll", "Core.dll", "Sf.Closed.dll"})
        JAGE_CHECK(std::ranges::count_if(dependencies, [&](const std::string& d) { return p::file_name(d) == name; }) == 1);
    const std::string runtime = p::join(dir, "runtime");
    JAGE_CHECK(pf::write(p::join(runtime, "runtime.json"), "{\"platform\": \"" + b::host_platform() + "\", \"commit\": \"" + jage::build::engine_commit_name() + "\", \"version\": \"" + jage::build::engine_version_name() + "\"}\n"));
    JAGE_CHECK(pf::write(p::join(runtime, "jage-player"), "player") && pf::write(p::join(runtime, "csharp/Jage.Runtime.dll"), "runtime assembly"));
    b::BuildOptions server;
    server.project = game;
    server.platform = b::host_platform();
    server.out = p::join(dir, "server");
    server.runtime = runtime;
    server.server = true;
    b::BuildResult built;
    JAGE_CHECK(jage::build::testing::listed_build(server, built, error));
    for (const std::string_view name : {"csharp/Game.dll", "csharp/Kit.dll", "csharp/Core.dll", "csharp/Sf.Closed.dll"})
        JAGE_CHECK(std::ranges::count_if(built.files, [&](const b::BuildFile& f) { return f.path == name; }) == 1);

    // a package the game reaches only through kit: its project's source and its built assembly are inputs of the game's build
    std::vector<jage::assets::GamePackage> packages;
    JAGE_CHECK(jage::assets::read_packages(game, packages, error) && packages.size() == 2 && packages[0].name == "sf-core" && !packages[0].direct);
    if (packages.size() != 2) return;
    const std::string stored = packages[0].folder;
    const std::string_view core_source = "namespace SfCore; public static class Core { public static int Value() => Sf.Closed.Secret.Value() + 1; }\n// edited\n";
    JAGE_CHECK(replace_stored(p::join(stored, "source/Core.cs"), std::vector<std::uint8_t>(core_source.begin(), core_source.end())));
    const p::ProcessResult transitive = pf::cli({"script", "build", "--project", game}, {});
    JAGE_CHECK(ran(transitive, 0) && member(transitive, "built") == "true");
    JAGE_CHECK(closed_assembly(closed, "namespace Sf.Closed; public static class Secret { public static int Value() => 7; public static int Other() => 8; }\n", il));
    JAGE_CHECK(replace_stored(p::join(stored, "lib/Sf.Closed.dll"), il));
    const p::ProcessResult reassembled = pf::cli({"script", "build", "--project", game}, {});
    JAGE_CHECK(ran(reassembled, 0) && member(reassembled, "built") == "true");

    const p::ProcessResult none = pf::cli({"script", "test", "--project", game, "--package", "sf-core"}, {});
    JAGE_CHECK(ran(none, 2) && pf::has(none.stdout_text + none.stderr_text, "package sf-core has no tests"));
    const p::ProcessResult unknown = pf::cli({"script", "test", "--project", game, "--package", "sf-audio"}, {});
    JAGE_CHECK(ran(unknown, 2) && pf::has(unknown.stdout_text + unknown.stderr_text, "hold no package of that name"));
    const p::ProcessResult nameless = pf::cli({"script", "test", "--project", game, "--package"}, {});
    JAGE_CHECK(ran(nameless, 2) && pf::has(nameless.stdout_text + nameless.stderr_text, "--package needs the name of a package"));
    const p::ProcessResult both = pf::cli({"script", "build", "--project", game, "--tests", "--package", "kit"}, {});
    JAGE_CHECK(ran(both, 1));
}
