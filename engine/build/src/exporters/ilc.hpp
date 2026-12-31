#pragma once
// A client's NativeAOT compile for a system that is not this one: the compiler package without the target's own, which its RID graph asks for and nothing uses.
#include <string>

namespace jage::build::detail {

struct IlcWithoutRidGraph {
    std::string properties, target;  // for the project's property group, and behind it
    explicit IlcWithoutRidGraph(const std::string& runtime_version) {
        const std::string targets = "$(RestorePackagesPath)/microsoft.dotnet.ilcompiler/" + runtime_version + "/build/Microsoft.DotNet.ILCompiler.SingleEntry.targets";
        properties = "    <ILCompilerTargetsPath Condition=\"Exists('" + targets + "')\">" + targets + "</ILCompilerTargetsPath>\n";
        target = "  <Target Name=\"JageIlcWithoutRidGraph\" AfterTargets=\"ProcessFrameworkReferences\">\n    <ItemGroup>\n"
                 "      <PackageReference Remove=\"Microsoft.DotNet.ILCompiler\" />\n      <PackageDownload Include=\"Microsoft.DotNet.ILCompiler\" Version=\"[" + runtime_version + "]\" />\n"
                 "    </ItemGroup>\n  </Target>\n";
    }
};

}  // namespace jage::build::detail
