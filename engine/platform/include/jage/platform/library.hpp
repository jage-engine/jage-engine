#pragma once
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <utility>

#include "jage/core/lifetime.hpp"

namespace jage::platform {

// A shared library loaded at run time; consoles without dynamic loading fail open.
class Library {
public:
    Library() = default;
    ~Library() { close(); }
    Library(const Library&) = delete;
    Library& operator=(const Library&) = delete;
    Library(Library&& o) noexcept : handle_(o.handle_), path_(std::move(o.path_)) { o.handle_ = nullptr; }
    Library& operator=(Library&& o) noexcept {
        if (this != &o) { close(); handle_ = o.handle_; path_ = std::move(o.path_); o.handle_ = nullptr; }
        return *this;
    }

    [[nodiscard]] bool open(std::string_view path, std::string& error);
    [[nodiscard]] void* symbol(const char* name) const noexcept JAGE_LIFETIMEBOUND;
    void close() noexcept;
    [[nodiscard]] bool loaded() const noexcept { return handle_ != nullptr; }
    [[nodiscard]] void* native_handle() const noexcept { return handle_; }  // the system's: equal for two spellings of one loaded file

private:
    void* handle_ = nullptr;
    std::string path_;  // what the unloader of a sanitizer build finds the image by
};

#if defined(__linux__) && !defined(__ANDROID__)
// Keeps each named library loaded now that defines one of `symbols` itself mapped until the process ends, whoever unloads it; returns how many.
std::size_t keep_libraries_defining(std::span<const char* const> symbols) noexcept;
#endif

// "lib<name>.dylib", "lib<name>.so" or "<name>.dll".
[[nodiscard]] std::string shared_library_name(std::string_view name);

}  // namespace jage::platform
