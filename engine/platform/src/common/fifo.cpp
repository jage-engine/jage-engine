#include "jage/platform/file.hpp"
#include "jage/core/platform_lacks.hpp"

#include <string>

#if !defined(_WIN32) && !defined(JAGE_PLATFORM_LACKS_FIFOS)
#include <sys/stat.h>
#endif

namespace jage::platform {

#if defined(_WIN32) || defined(JAGE_PLATFORM_LACKS_FIFOS)
bool fifos_available() noexcept { return false; }
bool make_fifo(std::string_view) { return false; }
#else
bool fifos_available() noexcept { return true; }
bool make_fifo(std::string_view path) {
    if (const detail::MountHit m = detail::mounted(path)) return detail::refuse_write(m, path, "pipe");
    return ::mkfifo(std::string(path).c_str(), 0600) == 0;
}
#endif

}  // namespace jage::platform
