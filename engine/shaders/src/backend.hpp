#pragma once
// The compiler behind a cache miss, chosen per program at link time: Slang (backend_slang.cpp) or none (backend_none.cpp).
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "roots.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::shaders::slang_boundary { class Sessions; }

namespace jage::shaders::backend {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
inline constexpr unsigned kMaxCompileWorkers = 2;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
inline constexpr unsigned kMaxCompileWorkers = 2;
#else
inline constexpr unsigned kMaxCompileWorkers = 8;
#endif
#else
inline constexpr unsigned kMaxCompileWorkers = 8;
#endif

struct Miss {
    const CompileRequest* request = nullptr;
    const std::string* source = nullptr;                         // the text the key hashed
    const std::map<std::string, std::string>* hashed = nullptr;  // every file the key hashed, by normalized path
    const std::vector<std::string>* search = nullptr;
    const ShaderRoots* roots = nullptr;                        // a file outside them is not found
    const std::vector<std::string>* defines = nullptr;        // the defines of the request's target
    const std::vector<std::string>* spirv_defines = nullptr;  // the defines of the SPIR-V form the uniformity pass reads
    ProfileRules rules;
    bool metal_quad_guard = false;
    bool check_later = false;                      // the uniformity pass is left to `check`
    slang_boundary::Sessions* sessions = nullptr;  // what the stages of one source share (open_sessions), on the thread that opened it
};

[[nodiscard]] bool present() noexcept;
// shaders::withhold_compiler: whether `present` is false in a program that has a compiler.
void withhold(bool withheld) noexcept;
// Compiles a miss into `r`, whose key the caller set; `r.ok` when the result may be cached. Thread-safe.
void compile(const Miss& miss, CompileResult& r);
// The uniformity pass a compile with `check_later` left out, for any stage but compute: its accesses go into `r`; false with the reason when nothing may be stored.
[[nodiscard]] bool check(const Miss& miss, CompileResult& r);
// The compiler's open sessions for the stages of one source, one group and thread at a time; none without a compiler.
[[nodiscard]] std::shared_ptr<slang_boundary::Sessions> open_sessions();
// Releases pooled compiler sessions (shaders::shutdown); caller drains in-flight compiles first.
void release() noexcept;
// Retains pooled compiler sessions across a batch scope and trims to at most one idle session on exit.
void enter_batch() noexcept;
void leave_batch() noexcept;
// Releases what the calling thread holds for its compiles; a thread that compiled calls it before it ends.
void release_thread() noexcept;

}  // namespace jage::shaders::backend
