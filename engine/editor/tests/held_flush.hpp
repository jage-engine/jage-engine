#pragma once
// Holds every flush of another thread than the test's own, so a save beside the frame stays unfinished until `go`.
#include <atomic>
#include <string>
#include <string_view>
#include <thread>

#include "jage/editor/file_transaction.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/timing.hpp"

namespace jage::editor::test {
struct HeldFlush {
    inline static std::atomic<bool> go{true}, there{false};
    inline static std::thread::id caller{};
    HeldFlush() {
        caller = std::this_thread::get_id();
        there = go = false;
        platform::detail::set_flush_pause([](void*, std::string_view) {
            if (std::this_thread::get_id() == caller) return;
            there = true;
            const jage::test::HangDeadline wait(60);
            while (!go && wait.open()) platform::sleep_ns(1'000'000);
        }, nullptr);
    }
    ~HeldFlush() {
        go = true;
        platform::detail::set_flush_pause(nullptr, nullptr);
    }
    HeldFlush(const HeldFlush&) = delete;
    HeldFlush& operator=(const HeldFlush&) = delete;
};

// Holds the flushes of a recovery copy alone: a save beside it ends.
struct HeldCopy {
    inline static std::atomic<bool> go{true};
    HeldCopy() {
        go = false;
        platform::detail::set_flush_pause([](void*, std::string_view path) {
            const jage::test::HangDeadline wait(60);
            while (path.find("recovery/documents") != std::string_view::npos && !go && wait.open()) platform::sleep_ns(1'000'000);
        }, nullptr);
    }
    ~HeldCopy() {
        go = true;
        platform::detail::set_flush_pause(nullptr, nullptr);
    }
    HeldCopy(const HeldCopy&) = delete;
    HeldCopy& operator=(const HeldCopy&) = delete;
};

// At "end" the files are the new ones and the step is still open: a process that ends now has them taken back. At "contents" nothing is replaced yet.
struct HeldSave {
    inline static std::atomic<bool> go{true}, there{false};
    explicit HeldSave(std::string_view stage = "end", FileFault then = FileFault::None) {
        there = go = false;
        set_file_fault([caller = std::this_thread::get_id(), stage = std::string(stage), then](std::string_view at) {
            if (at != stage || std::this_thread::get_id() == caller) return FileFault::None;
            there = true;
            const jage::test::HangDeadline wait(60);
            while (!go && wait.open()) platform::sleep_ns(1'000'000);
            return then;
        });
    }
    ~HeldSave() {
        go = true;
        set_file_fault({});
    }
    HeldSave(const HeldSave&) = delete;
    HeldSave& operator=(const HeldSave&) = delete;
};

// Holds every import of a model right before it writes its result; one the test's own thread helps with goes on.
struct HeldImport {
    inline static std::atomic<bool> go{true}, there{false};
    inline static std::thread::id caller{};
    HeldImport() {
        caller = std::this_thread::get_id();
        there = go = false;
        platform::detail::set_write_pause([](void*, std::string_view path) {
            if (!path.ends_with("model.bin")) return;
            there = true;
            const jage::test::HangDeadline wait(60);
            while (std::this_thread::get_id() != caller && !go && wait.open()) platform::sleep_ns(1'000'000);
        }, nullptr);
    }
    ~HeldImport() {
        go = true;
        platform::detail::set_write_pause(nullptr, nullptr);
    }
    HeldImport(const HeldImport&) = delete;
    HeldImport& operator=(const HeldImport&) = delete;
};

inline bool comes(const std::atomic<bool>& what) {
    const jage::test::HangDeadline wait(60);
    while (!what && wait.open()) platform::sleep_ns(1'000'000);
    return what;
}
// Lets the drive go on a moment after the window's thread began to wait for it.
struct GoesOn {
    std::thread later;
    explicit GoesOn(std::atomic<bool>& go) : later([&go] { platform::sleep_ns(50'000'000); go = true; }) {}
    ~GoesOn() { later.join(); }
    GoesOn(const GoesOn&) = delete;
    GoesOn& operator=(const GoesOn&) = delete;
};
}  // namespace jage::editor::test
