// An installed APK read as a zip: its libraries mounted, the package verified as the device reads it (manual 28, "Android").
#include <memory>
#include <utility>

#include "jage/build/android.hpp"
#include "jage/platform/process.hpp"

namespace jage::build::android {

bool mount_package_libraries(std::string& error) {
    const platform::PackageRoots roots = platform::package_roots();
    if (roots.archive.empty() || roots.libraries.empty()) return true;
    auto tree = std::make_shared<ApkTree>();
    if (!tree->open(roots.archive, "lib/" + std::string(kAbi) + "/", error)) return false;
    platform::mount(roots.libraries, std::move(tree));
    return true;
}

bool verify_package(std::string_view apk, std::string_view public_key, VerifyReport& out, std::string& error) {
    auto assets = std::make_shared<ApkTree>();
    auto libraries = std::make_shared<ApkTree>();
    if (!assets->open(apk, "assets/", error) || !libraries->open(apk, "lib/", error)) return false;
    // the device's two roots, stood in for by paths no file system holds; lib/ keeps per-ABI subfolders so every ABI verifies
    const std::string root = platform::normalize(platform::join(platform::process_temp_directory(), "verify-package"));
    const platform::PackageRoots before = platform::package_roots();
    const platform::PackageRoots roots{platform::join(root, "assets"), platform::join(root, "lib"), std::string(apk)};
    platform::mount(roots.layout, assets);
    platform::mount(roots.libraries, libraries);
    platform::set_package_roots(roots);
    const bool ok = verify_build(roots.layout, public_key, out, error);
    platform::set_package_roots(before);
    platform::unmount(roots.libraries);
    platform::unmount(roots.layout);
    if (!ok) return false;
    std::vector<platform::FileInfo> abis;
    if (libraries->list("", abis))
        for (const platform::FileInfo& abi : abis) {
            if (!abi.directory) continue;
            std::vector<platform::FileInfo> libs;
            if (!libraries->list(abi.name, libs)) continue;
            for (const platform::FileInfo& f : libs) {
                if (f.directory) continue;
                const std::string rel = abi.name + "/" + f.name;
                std::uint64_t offset = 0;
                if (!libraries->offset_of(rel, offset)) out.mismatches.push_back("lib/" + rel + " is compressed in the package: the linker maps only a stored library");
                else if (offset % kLibraryAlignment != 0) out.mismatches.push_back("lib/" + rel + " starts at byte " + std::to_string(offset) + " of the package, not on a 16 KiB boundary the linker maps it from");
            }
        }
    return true;
}

}  // namespace jage::build::android
