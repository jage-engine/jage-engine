#pragma once
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string_view>

#include "jage/platform/thread.hpp"

namespace jage::build {

// What a person at a terminal reads while a build runs (manual 28, "What a build says"): a line per stage with its time, and one whenever nothing was
// written for `quiet` seconds. It ends before the build's own result is printed.
class BuildTalk {
public:
    explicit BuildTalk(std::FILE* out, double quiet = 10.0);
    ~BuildTalk();
    BuildTalk(const BuildTalk&) = delete;
    BuildTalk& operator=(const BuildTalk&) = delete;
    void ended(std::string_view stage, double seconds);

private:
    void breathe();
    std::FILE* out_;
    double quiet_;
    std::chrono::steady_clock::time_point started_, written_;
    std::mutex mutex_;
    std::condition_variable changed_;
    bool over_ = false;
    platform::ThreadHandle breath_;
};

}  // namespace jage::build
