#pragma once
#include <chrono>
#include <cstdio>
#include <memory>
#include <span>
#include <string_view>

namespace jage::platform::posix {

using StreamSink = void (*)(std::string_view, void*);

class StreamForwarder {
public:
    StreamForwarder() = default;
    StreamForwarder(const StreamForwarder&) = delete;
    StreamForwarder& operator=(const StreamForwarder&) = delete;
    ~StreamForwarder();
    // The stream and sink context outlive the forwarding and flush threads, including after a drain timeout.
    [[nodiscard]] bool redirect(std::FILE* stream, StreamSink sink, void* context);
    [[nodiscard]] static bool drain(std::span<StreamForwarder> streams, std::chrono::milliseconds bound);

private:
    struct State;
    struct Flush;
    static void forward(void* arg);
    static void flush(void* arg);
    [[nodiscard]] bool finish_writes(std::chrono::steady_clock::time_point deadline);
    std::shared_ptr<State> state_;
    std::shared_ptr<Flush> flush_;
    std::FILE* stream_ = nullptr;
    int saved_ = -1;
};

}  // namespace jage::platform::posix
