#pragma once
// The Slang boundary, internal to jage::shaders and part of the Slang build only; nothing here throws.
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "roots.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::shaders::slang_boundary {

// The text of each file the derivation key hashed, by normalized path.
using HashedTexts = std::map<std::string, std::string>;
// The open Slang sessions of one source (manual 07, "One session for a source's stages"), made, used and released on one thread.
class Sessions;
[[nodiscard]] std::shared_ptr<Sessions> open_sessions();
enum class Keep : std::uint8_t { Nothing, Code, Check };  // which session of `sessions` a compile takes and leaves open
// One Slang compile of `req.entry` from the hashed texts; a file outside `roots` is not found; `unhashed` gets the files it read beyond them; false on a Slang exception. Thread-safe across distinct global sessions.
[[nodiscard]] bool compile_entry(const CompileRequest& req, const std::string& source_text, const HashedTexts& hashed, Target target, bool optimize, bool debug, const std::vector<std::string>& defines, const std::vector<std::string>& search, const ShaderRoots& roots,
                                 std::vector<std::uint8_t>& out, std::string& diagnostics, CompileResult* reflect, std::vector<std::string>* unhashed, Sessions* sessions = nullptr, Keep keep = Keep::Nothing) noexcept;
// Releases all pooled global sessions (shaders::shutdown).
void release() noexcept;
// Releases the calling thread's session and those of ended threads: a thread that compiled calls it before it ends.
void release_thread() noexcept;
// Retains up to kMaxCompileWorkers pooled sessions while a batch scope is active; trims to one idle session on exit.
void enter_batch() noexcept;
void leave_batch() noexcept;
// Test hook: the next compile_entry throws `message` from inside the Slang call sequence; no compile in flight.
void throw_on_next_compile_for_test(std::string message) noexcept;
// Test hook: the next compile_entry runs `action` before Slang reads any file, the moment between the key and the compile; no compile in flight.
void run_before_next_compile_for_test(std::function<void()> action);
// Test hook: while the lock is held no global session is made or released.
[[nodiscard]] std::unique_lock<std::mutex> hold_sessions_for_test();
// Test hooks: reset and inspect peak concurrent Slang compiles observed across global sessions.
void reset_peak_concurrency_for_test() noexcept;
[[nodiscard]] std::uint32_t peak_concurrency_for_test() noexcept;
// Test hook: the Slang sessions made so far, each of which checked a source's module.
[[nodiscard]] std::uint64_t sessions_opened_for_test() noexcept;

}  // namespace jage::shaders::slang_boundary
