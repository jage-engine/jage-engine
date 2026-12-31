#include "jage/platform/library.hpp"

namespace jage::platform {

bool Library::open(std::string_view path, std::string& error) {
    error = "this platform loads no shared libraries: " + std::string(path) + " links statically";
    return false;
}

void* Library::symbol(const char*) const noexcept JAGE_LIFETIMEBOUND { return nullptr; }

void Library::close() noexcept { handle_ = nullptr; }

std::string shared_library_name(std::string_view name) { return std::string(name); }

}  // namespace jage::platform
