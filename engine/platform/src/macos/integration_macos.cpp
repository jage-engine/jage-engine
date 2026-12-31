// macOS application entry: the person's own copy of the bundle is the entry, made known to Launch Services at its own path (manual 04, "System integration").
#include <CoreServices/CoreServices.h>

#include <string>

#include "jage/platform/file.hpp"
#include "jage/platform/integration.hpp"

namespace jage::platform {

bool add_application_entry(const IntegrationRoots& roots, const ApplicationEntry& entry, IntegrationRecord&, std::string& error) {
    const std::string bundle = entry.target.empty() ? std::string() : normalize(entry.target);
    if (bundle.empty() || bundle.front() != '/' || !bundle.ends_with(".app") || !exists(join(bundle, "Contents/Info.plist"))) {
        error = entry.target + " is no application bundle with Contents/Info.plist at an absolute path";
        return false;
    }
    if (detail::entry_kind(bundle) == detail::EntryKind::Link) { error = bundle + " is a link; the entry is the person's own copy of the bundle at its own path"; return false; }
    if (!roots.register_with_system) return true;
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, reinterpret_cast<const UInt8*>(bundle.data()), static_cast<CFIndex>(bundle.size()), true);
    const OSStatus status = url != nullptr ? LSRegisterURL(url, true) : static_cast<OSStatus>(paramErr);
    if (url != nullptr) CFRelease(url);
    if (status != noErr) { error = "Launch Services did not register " + bundle + " (status " + std::to_string(status) + ")"; return false; }
    return true;
}

}  // namespace jage::platform
