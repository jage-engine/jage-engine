// The Linux exporter: a plain folder with <Name>, its desktop entry and its icons; its SPIR-V compiles on every host, its C# links on Linux, and on macOS with the engine's own linker (manual 28, "Hosts and targets").
#include <algorithm>

#include "../elf_needs.hpp"
#include "../json_members.hpp"
#include "builtin.hpp"
#include "desktop_launch.hpp"
#include "ilc.hpp"
#include "jage/assets/app_icon.hpp"
#include "jage/build/app.hpp"
#include "jage/build/build.hpp"
#include "jage/build/export_package.hpp"
#include "jage/core/engine_part.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/integration.hpp"

namespace jage::build {
namespace {

// The C library's link files of a portable engine's runtime (cmake/JageLinuxSysroot.cmake).
constexpr std::string_view kSysroot = "sysroot";
constexpr std::string_view kLldVersion = JAGE_LLD_VERSION_TEXT;

// The engine's linker on macOS: lld and llvm-objcopy (cmake/JageLld.cmake); JAGE_LLD_DIR names another folder.
std::string linker_folder() {
    std::string folder;
    if (!platform::get_env("JAGE_LLD_DIR", folder) || folder.empty()) folder = platform::join(engine_root_directory(), "share/jage/lld");
    return platform::exists(platform::join(folder, "lld")) ? platform::absolute_path(folder) : std::string();
}

// NativeAOT's own LinkNative starts the machine's clang; this one starts lld with what clang adds for a Linux library: the C start files, the C library and GCC's.
constexpr std::string_view kLinkTarget = R"xml(  <Target Name="LinkNative" Inputs="$(NativeObject);@(NativeLibrary)" Outputs="$(NativeBinary)" DependsOnTargets="$(LinkNativeDependsOn)">
    <PropertyGroup>
      <JageLib>$(JageSysroot)/usr/lib/x86_64-linux-gnu</JageLib>
      <JageGcc>$(JageSysroot)/usr/lib/gcc/x86_64-linux-gnu/10</JageGcc>
    </PropertyGroup>
    <ItemGroup>
      <JageLink Include="-m elf_x86_64" />
      <JageLink Include="--sysroot=&quot;$(JageSysroot)&quot;" />
      <JageLink Include="-shared" />
      <JageLink Include="-o &quot;$(NativeBinary)&quot;" />
      <JageLink Include="--eh-frame-hdr --hash-style=gnu --build-id=sha1 --discard-all --gc-sections" />
      <JageLink Include="-z relro -z now -e 0x0" />
      <JageLink Include="-z stack-size=$(IlcDefaultStackSize)" Condition="'$(IlcDefaultStackSize)' != ''" />
      <JageLink Include="--version-script=&quot;$(ExportsFile)&quot; --export-dynamic" Condition="'$(ExportsFile)' != ''" />
      <JageLink Include="-T &quot;$(NativeIntermediateOutputPath)sections.ld&quot;" />
      <JageLink Include="&quot;$(JageLib)/crti.o&quot; &quot;$(JageGcc)/crtbeginS.o&quot;" />
      <JageLink Include="-L&quot;$(JageGcc)&quot; -L&quot;$(JageSysroot)/lib/x86_64-linux-gnu&quot; -L&quot;$(JageLib)&quot;" />
      <JageLink Include="&quot;$(NativeObject)&quot;" />
      <JageLink Include="@(NativeLibrary->'&quot;%(Identity)&quot;')" />
      <JageLink Include="--as-needed" />
      <JageLink Include="@(NativeSystemLibrary->'-l%(Identity)')" />
      <JageLink Include="@(ExtraLinkerArg)" />
      <JageLink Include="-lpthread -lc -lgcc -lgcc_s" />
      <JageLink Include="&quot;$(JageGcc)/crtendS.o&quot; &quot;$(JageLib)/crtn.o&quot;" />
    </ItemGroup>
    <MakeDir Directories="$([System.IO.Path]::GetDirectoryName($(NativeBinary)))" />
    <WriteLinesToFile File="$(NativeIntermediateOutputPath)sections.ld" Lines="OVERWRITE_SECTIONS { __modules : { KEEP(*(__modules)) } }" Overwrite="true" />
    <WriteLinesToFile File="$(NativeIntermediateOutputPath)link.rsp" Lines="@(JageLink)" Overwrite="true" />
    <Exec Command="lld -flavor gnu @&quot;$(NativeIntermediateOutputPath)link.rsp&quot;" />
    <Exec Command="llvm-objcopy --only-keep-debug &quot;$(NativeBinary)&quot; &quot;$(NativeBinary)$(NativeSymbolExt)&quot;" />
    <Exec Command="llvm-objcopy --strip-debug --strip-unneeded &quot;$(NativeBinary)&quot;" />
    <Exec Command="llvm-objcopy --add-gnu-debuglink=&quot;$(NativeBinary)$(NativeSymbolExt)&quot; &quot;$(NativeBinary)&quot;" />
  </Target>
)xml";

// The icons of a theme: the sizes a launcher and the window take (window_x11.cpp reads them beside the program).
constexpr std::uint32_t kIconSizes[] = {16, 32, 48, 64, 128, 256, 512};

class LinuxJob final : public ExportJob {
public:
    bool check_options(std::string& error) override {
        return detail::desktop_check_launch_options(*in_.options, "linux", error);
    }
    bool open(const core::json::Value&, const AppSettings& app, std::string&) override {
        app_ = app;
        program_ = app_program_file(app.name, "linux");
        return true;
    }
    bool runtime_file(std::string_view rel, LayoutFile& f) const override {
        if (rel.starts_with("sysroot/") || !ExportJob::runtime_file(rel, f)) return false;
        if (f.executable) f.path = program_;
        return true;
    }
    bool meta_files(std::vector<LayoutFile>& files, std::string& error) override {
        if (in_.options->server) return true;
        platform::ApplicationEntry entry;
        entry.id = app_.identifier;
        entry.name = app_.name;
        entry.beside = program_;
        entry.window_class = platform::window_class_name(program_);
        entry.categories.clear();
        if (app_.category.ends_with("games")) entry.categories.emplace_back("Game");
        std::string text;
        if (!platform::detail::desktop_entry_text(entry, app_.identifier, text, error)) { error = "the game's desktop entry: " + error; return false; }
        files.push_back(LayoutFile{app_.identifier + ".desktop", "meta", {}, std::vector<std::uint8_t>(text.begin(), text.end()), false});
        std::vector<assets::IconPng> icons;
        if (!app_icon_pngs(in_.project, app_, kIconSizes, icons, error)) return false;
        for (assets::IconPng& icon : icons) {
            const std::string size = std::to_string(icon.size);
            files.push_back(LayoutFile{"icons/hicolor/" + size + "x" + size + "/apps/" + app_.identifier + ".png", "meta", {}, std::move(icon.png), false});
        }
        return true;
    }
    // the C library the written files ask for, the file that asks for the newest, and the system libraries that are not the C library's own
    bool finish_layout(BuildResult& result, const WriteChanged&, std::string& error) override {
        std::uint32_t glibc = 0;
        std::string asks;
        std::vector<std::string> libraries;
        for (const BuildFile& f : result.files) {
            std::vector<std::uint8_t> bytes;
            detail::ElfNeeds needs;
            if (f.path != program_ && f.path.find(".so") == std::string::npos) continue;
            if (!platform::read_file(platform::join(result.layout, f.path), bytes)) { error = "cannot read " + f.path + " of the written layout"; return false; }
            if (!detail::read_elf_needs(bytes, needs)) continue;
            if (needs.glibc > glibc) { glibc = needs.glibc; asks = f.path; }
            for (std::string& l : needs.libraries) {
                const bool shipped = std::any_of(result.files.begin(), result.files.end(), [&](const BuildFile& o) { return platform::file_name(o.path) == l; });
                const bool of_glibc = l == "libc.so.6" || l == "libm.so.6" || l == "libdl.so.2" || l == "libpthread.so.0" || l == "librt.so.1" || l.starts_with("ld-linux");
                if (!shipped && !of_glibc && std::find(libraries.begin(), libraries.end(), l) == libraries.end()) libraries.push_back(std::move(l));
            }
        }
        if (glibc == 0) return true;
        std::sort(libraries.begin(), libraries.end());
        std::string names;
        core::json::Array list;
        for (const std::string& l : libraries) { names += (names.empty() ? "" : ", ") + l; list.emplace_back(core::json::Value(l)); }
        result.report.emplace_back("glibc", core::json::Value(detail::glibc_text(glibc)));
        result.report.emplace_back("system_libraries", core::json::Value(std::move(list)));
        result.report_lines.push_back("  system: glibc " + detail::glibc_text(glibc) + " or newer (" + asks + ")" + (names.empty() ? "" : ", " + names));
        if (!in_.options->server && glibc > detail::kSteamRuntimeGlibc)
            result.warnings.push_back("this client needs glibc " + detail::glibc_text(glibc) + " (" + asks + "), newer than the " + detail::glibc_text(detail::kSteamRuntimeGlibc) +
                                      " of the Steam Runtime 3: it does not start on an older system; a client for players is built with the portable engine (manual 28, \"Linux clients\")");
        return true;
    }

private:
    AppSettings app_;
    std::string program_;
};

class LinuxExporter final : public Exporter {
public:
    std::string_view name() const override { return "linux"; }
    std::string_view display_name() const override { return "Linux"; }
    std::string_view family() const override { return "desktop"; }
    std::span<const ExporterOption> options() const override { return detail::kDesktopLaunchOptions; }
    bool launches(const BuildOptions& o) const override { return detail::desktop_launches(o); }
    bool launch(const BuildOptions& o, const BuildResult& r, bool json, core::json::Object& report, int& exit_code, std::string& error) const override {
        return detail::desktop_launch(name(), display_name(), o, r, json, report, exit_code, error);
    }
    // another host plays the census on its own device and compiles the requests for SPIR-V
    CensusTraits census(std::string_view host) const override { return host == name() ? CensusTraits{} : CensusTraits{true, "spirv", {}, {}}; }
    std::unique_ptr<ExportJob> make_job() const override { return std::make_unique<LinuxJob>(); }
    // the game's C# links against the runtime's C library where it carries one, so the client keeps its glibc on both hosts
    bool native_target(const NativeGame& game, const core::json::Value& aot, NativeTarget& out, std::string& error) const override {
        const std::string sysroot = platform::absolute_path(platform::join(game.runtime, kSysroot));
        std::string version;
        const bool carried = platform::read_text(platform::join(sysroot, "version.txt"), version);
        out.key = carried ? "sysroot " + version : std::string();
        if (host_platform() == name()) {
            if (carried) out.properties.push_back("SysRoot=" + sysroot);
            return true;
        }
        if (error = csharp_lacks(game.runtime); !error.empty()) return false;
        const detail::IlcWithoutRidGraph ilc(detail::string_or_empty(aot, "runtime_version"));
        out.project = "  <PropertyGroup>\n    <UseAppHost>false</UseAppHost>\n" + ilc.properties + "  </PropertyGroup>\n" + ilc.target;
        out.targets = kLinkTarget;
        out.tools = linker_folder();
        out.key += "lld " + std::string(kLldVersion) + "\n";
        out.properties = {"JageSysroot=" + sysroot, "DisableUnsupportedError=true", "CppCompilerAndLinker=lld", "ObjCopyName=llvm-objcopy"};
        return true;
    }
    // csharp_lacks names what a Mac is missing
    std::string csharp_refused(std::string_view host) const override {
        return host == name() || host == "macos" ? std::string() : "NativeAOT compiles the game for Linux here, but its link needs a linker and a C library for Linux, which the engine has on macOS and Linux: build it on Linux, or ship the game as a C++ module built there (--module)";
    }
    std::string csharp_lacks(std::string_view runtime) const override {
        if (host_platform() == name()) return {};
        const std::string sysroot = platform::join(runtime, kSysroot);
        if (!platform::exists(platform::join(sysroot, "version.txt")))
            return "the Linux runtime at " + std::string(runtime) + " carries no C library to link the game against (sysroot): take the Linux export package of the engine for players, or build it on Linux";
        std::string why;
        if (!linker_folder().empty() || (core::fetch_engine_part(kPartLld, why) && !linker_folder().empty())) return {};
        return !why.empty() ? why : "this engine has no linker for Linux (share/jage/lld; in a source tree the target jage_lld builds it): build it on Linux";
    }
};

}  // namespace

const Exporter& detail::linux_exporter() noexcept {
    static const LinuxExporter exporter;
    return exporter;
}

}  // namespace jage::build
