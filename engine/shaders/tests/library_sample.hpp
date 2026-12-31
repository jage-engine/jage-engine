#pragma once
// The library sweeps' sample under a sanitizer: one entry of each library file (manual 07, "Tests under a sanitizer").
#include "jage/platform/file.hpp"
#include "jage/shaders/compiler.hpp"
#include "jage/test/test.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

namespace jage::shaders::test {

// Entry `index` of the `count` entries a library file declares is swept: always, under a sanitizer only the one its file name picks.
inline bool swept_entry(std::string_view file, std::size_t index, std::size_t count) {
    if (!jage::test::sanitized() || count == 0) return true;
    std::uint32_t h = 2166136261u;
    for (const char c : file) h = (h ^ static_cast<unsigned char>(c)) * 16777619u;
    return index == h % count;
}

// Combination `at` of a sweep over axes `sizes` compiles: always, under a sanitizer only on the diagonal (value i modulo each axis, so every value once).
inline bool on_diagonal(std::initializer_list<std::size_t> at, std::initializer_list<std::size_t> sizes) {
    if (!jage::test::sanitized()) return true;
    std::size_t n = 0;
    for (const std::size_t s : sizes) n = std::max(n, s);
    for (std::size_t i = 0; i < n; ++i) {
        bool hit = true;
        for (auto a = at.begin(), s = sizes.begin(); a != at.end() && s != sizes.end(); ++a, ++s) hit = hit && i % *s == *a;
        if (hit) return true;
    }
    return false;
}

// The requests of `library_requests` a sweep compiles: all of them, under a sanitizer one of each file.
inline std::vector<CompileRequest> swept(const std::vector<CompileRequest>& requests) {
    std::vector<CompileRequest> out;
    for (std::size_t begin = 0; begin < requests.size();) {
        std::size_t end = begin;
        while (end < requests.size() && requests[end].source_path == requests[begin].source_path) ++end;
        const std::string file(platform::file_name(requests[begin].source_path));
        for (std::size_t i = begin; i < end; ++i)
            if (swept_entry(file, i - begin, end - begin)) out.push_back(requests[i]);
        begin = end;
    }
    return out;
}

}  // namespace jage::shaders::test
