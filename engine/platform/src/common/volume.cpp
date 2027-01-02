// The drive a folder lies on, by a name that stays when the drive is taken off and comes back (manual 04, "Files").
#include <mutex>

#include "jage/platform/file.hpp"
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#if defined(__APPLE__) && TARGET_OS_OSX
#include <sys/attr.h>
#include <sys/mount.h>
#include <unistd.h>
#elif defined(__linux__)
#include <dirent.h>
#include <sys/stat.h>
#include <sys/vfs.h>

#include <cstdio>
#include <cstring>

#include "../posix/interrupted.hpp"
#endif

namespace jage::platform {
namespace {
struct TestVolume { std::mutex mutex; std::string folder, id; };
TestVolume& test_volume() { static auto& t = *new TestVolume; return t; }

// Never the device number: the system gives the same drive another one when it comes back.
std::string volume_name(const std::string& folder) {
#if defined(__APPLE__) && TARGET_OS_OSX
    struct ::statfs fs{};
    if (::statfs(folder.c_str(), &fs) != 0) return {};
    struct ::attrlist want{};
    want.bitmapcount = ATTR_BIT_MAP_COUNT;
    want.volattr = ATTR_VOL_INFO | ATTR_VOL_UUID;
    struct __attribute__((packed, aligned(4))) { std::uint32_t length; std::uint8_t uuid[16]; } got{};
    if (::getattrlist(fs.f_mntonname, &want, &got, sizeof got, 0) == 0 && got.length == sizeof got) {
        std::string out;
        for (const std::uint8_t b : got.uuid) for (const int shift : {4, 0}) out += "0123456789abcdef"[(b >> shift) & 15];
        if (out.find_first_not_of('0') != std::string::npos) return out;
    }
    return std::string(fs.f_fstypename) + ":" + fs.f_mntfromname;  // a share by its server and name
#elif defined(__linux__)
    struct ::stat at{};
    if (::stat(folder.c_str(), &at) != 0) return {};
    constexpr const char* kByUuid = "/dev/disk/by-uuid";
    std::string out;
    if (DIR* const all = detail::open_directory(kByUuid); all != nullptr) {
        while (const ::dirent* const e = detail::next_entry(all)) {
            struct ::stat device{};
            if (::stat((std::string(kByUuid) + "/" + e->d_name).c_str(), &device) == 0 && S_ISBLK(device.st_mode) && device.st_rdev == at.st_dev) { out = e->d_name; break; }
        }
        (void)::closedir(all);
    }
    struct ::statfs fs{};
    if (!out.empty() || ::statfs(folder.c_str(), &fs) != 0) return out;
    std::uint32_t id[2]{};
    static_assert(sizeof fs.f_fsid == sizeof id);
    std::memcpy(id, &fs.f_fsid, sizeof id);
    char text[40];
    std::snprintf(text, sizeof text, "%08x:%08x%08x", static_cast<unsigned>(fs.f_type), static_cast<unsigned>(id[0]), static_cast<unsigned>(id[1]));
    return text;
#elif defined(_WIN32)
    return detail::volume_serial(folder);
#else
    (void)folder;
    return {};
#endif
}
}  // namespace

void detail::set_volume(std::string_view folder, std::string_view id) {
    TestVolume& t = test_volume();
    const std::lock_guard lock(t.mutex);
    t.folder = folder;
    t.id = id;
}

bool volume_of(std::string_view folder, std::string& id) {
    id.clear();
    if (!is_directory(folder)) return false;
    if (detail::mounted(folder)) return true;
    {
        TestVolume& t = test_volume();
        const std::lock_guard lock(t.mutex);
        if (!t.folder.empty() && t.folder == folder) { id = t.id; return true; }
    }
    id = volume_name(std::string(folder));
    return true;
}

}  // namespace jage::platform
