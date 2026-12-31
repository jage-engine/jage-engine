#include <dlfcn.h>
#if defined(__linux__) && !defined(__ANDROID__)
#include <link.h>

#include <vector>
#endif

#include "jage/platform/library.hpp"
#include "jage/platform/confine.hpp"

#if defined(__APPLE__) && defined(__has_feature)
#if __has_feature(address_sanitizer)
#define JAGE_ASAN_IMAGE_SHADOW 1
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <sanitizer/asan_interface.h>
#include <sys/stat.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>
#include <vector>
#endif
#endif

namespace jage::platform {

namespace {

#if defined(JAGE_ASAN_IMAGE_SHADOW)
// ASan on macOS never unregisters the globals of a dlclose'd image, so their red zones outlive its pages and a later image at the same addresses trips on them.
// The image is found by file identity, its segments kept while it is mapped and their shadow cleared once it is gone.
struct Image {
    const void* header = nullptr;
    std::vector<std::pair<std::uintptr_t, std::size_t>> segments;
};

Image find_image(const std::string& path) {
    Image image;
    struct stat want {};
    if (::stat(path.c_str(), &want) != 0) return image;
    for (std::uint32_t i = 0, n = _dyld_image_count(); i < n; ++i) {
        const char* name = _dyld_get_image_name(i);
        struct stat have {};
        if (name == nullptr || ::stat(name, &have) != 0 || have.st_dev != want.st_dev || have.st_ino != want.st_ino) continue;
        const void* header = _dyld_get_image_header(i);
        const auto slide = static_cast<std::uintptr_t>(_dyld_get_image_vmaddr_slide(i));
        const auto* mh = static_cast<const mach_header_64*>(header);
        const void* at = mh + 1;
        for (std::uint32_t c = 0; c < mh->ncmds; ++c) {
            const auto* lc = static_cast<const load_command*>(at);
            if (lc->cmd == LC_SEGMENT_64) {
                const auto* seg = static_cast<const segment_command_64*>(at);
                if (seg->vmsize != 0 && std::strncmp(seg->segname, SEG_PAGEZERO, sizeof(seg->segname)) != 0) image.segments.emplace_back(static_cast<std::uintptr_t>(seg->vmaddr) + slide, static_cast<std::size_t>(seg->vmsize));
            }
            at = static_cast<const void*>(static_cast<const std::uint8_t*>(at) + lc->cmdsize);
        }
        image.header = header;
        break;
    }
    return image;
}

bool still_mapped(const void* header) {
    for (std::uint32_t i = 0, n = _dyld_image_count(); i < n; ++i)
        if (_dyld_get_image_header(i) == header) return true;
    return false;
}
#endif

}  // namespace

bool Library::open(std::string_view path, std::string& error) {
    close();
    if (detail::refused_library(path, error)) return false;
    const std::string p(path);
    handle_ = ::dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle_ == nullptr) {
        const char* why = ::dlerror();
        error = why != nullptr ? why : ("cannot load " + p);
        return false;
    }
    path_ = p;
    return true;
}

void* Library::symbol(const char* name) const noexcept JAGE_LIFETIMEBOUND { return handle_ != nullptr ? ::dlsym(handle_, name) : nullptr; }

void Library::close() noexcept {
    if (handle_ == nullptr) return;
#if defined(JAGE_ASAN_IMAGE_SHADOW)
    const Image image = find_image(path_);
    ::dlclose(handle_);
    if (image.header != nullptr && !still_mapped(image.header))
        for (const auto& [begin, size] : image.segments) __asan_unpoison_memory_region(reinterpret_cast<void*>(begin), size);
#else
    ::dlclose(handle_);
#endif
    handle_ = nullptr;
    path_.clear();
}

#if defined(__linux__) && !defined(__ANDROID__)
std::size_t keep_libraries_defining(std::span<const char* const> symbols) noexcept {
    std::vector<std::string> paths;
    (void)::dl_iterate_phdr([](dl_phdr_info* info, std::size_t, void* data) {
        if (info->dlpi_name != nullptr && info->dlpi_name[0] != '\0') static_cast<std::vector<std::string>*>(data)->emplace_back(info->dlpi_name);
        return 0;
    }, &paths);
    std::size_t kept = 0;
    for (const std::string& path : paths) {
        void* handle = ::dlopen(path.c_str(), RTLD_LAZY | RTLD_NOLOAD);
        if (handle == nullptr) continue;
        bool defines = false;
        for (const char* symbol : symbols) {
            Dl_info where {};
            const void* at = ::dlsym(handle, symbol);
            if (at != nullptr && ::dladdr(at, &where) != 0 && where.dli_fname != nullptr && path == where.dli_fname) { defines = true; break; }
        }
        if (defines) {
            if (void* pinned = ::dlopen(path.c_str(), RTLD_LAZY | RTLD_NOLOAD | RTLD_NODELETE); pinned != nullptr) { ::dlclose(pinned); ++kept; }
        }
        ::dlclose(handle);
    }
    return kept;
}
#endif

std::string shared_library_name(std::string_view name) {
#if defined(__APPLE__)
    return "lib" + std::string(name) + ".dylib";
#else
    return "lib" + std::string(name) + ".so";
#endif
}

void detail::leave_working_folder_out() noexcept {}

}  // namespace jage::platform
