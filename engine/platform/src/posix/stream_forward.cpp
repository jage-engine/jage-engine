#include "stream_forward.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <condition_variable>
#include <mutex>
#include <new>
#include <string>
#include <utility>

#include "jage/platform/thread.hpp"

namespace jage::platform::posix {

struct StreamForwarder::State {
    int fd = -1;
    StreamSink sink = nullptr;
    void* context = nullptr;
    std::mutex mutex;
    std::condition_variable ready;
    bool done = false;
    bool ok = true;
};

struct StreamForwarder::Flush {
    std::FILE* stream = nullptr;
    std::mutex mutex;
    std::condition_variable ready;
    bool done = false;
    bool ok = false;
};

void StreamForwarder::flush(void* arg) {
    const std::unique_ptr<std::shared_ptr<Flush>> owner(static_cast<std::shared_ptr<Flush>*>(arg));
    Flush& flush = **owner;
    const bool ok = std::fflush(flush.stream) == 0;
    {
        const std::lock_guard lock(flush.mutex);
        flush.ok = ok;
        flush.done = true;
    }
    flush.ready.notify_all();
}

void StreamForwarder::forward(void* arg) {
    const std::unique_ptr<std::shared_ptr<State>> owner(static_cast<std::shared_ptr<State>*>(arg));
    State& state = **owner;
    std::string pending;
    char buf[1024];
    bool ok = true;
    for (;;) {
        const ssize_t n = ::read(state.fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { ok = n == 0; break; }
        pending.append(buf, static_cast<std::size_t>(n));
        for (std::size_t nl = pending.find('\n'); nl != std::string::npos; nl = pending.find('\n')) {
            state.sink(std::string_view(pending).substr(0, nl), state.context);
            pending.erase(0, nl + 1);
        }
    }
    if (!pending.empty()) state.sink(pending, state.context);
    ::close(state.fd);
    {
        const std::lock_guard lock(state.mutex);
        state.ok = ok;
        state.done = true;
    }
    state.ready.notify_all();
}

bool StreamForwarder::redirect(std::FILE* stream, StreamSink sink, void* context) {
    if (state_ || stream == nullptr || sink == nullptr) return false;
    int fds[2];
    const int saved = ::dup(::fileno(stream));
    if (saved < 0) return false;
    if (::pipe(fds) != 0) { ::close(saved); return false; }
    auto state = std::make_shared<State>();
    state->fd = fds[0];
    state->sink = sink;
    state->context = context;
    auto* owner = new (std::nothrow) std::shared_ptr<State>(state);
    ThreadHandle thread;
    if (owner == nullptr || !start_thread_with_stack(ThreadKind::Service, std::size_t{64} << 10, &forward, owner, thread)) {
        delete owner;
        ::close(fds[0]);
        ::close(fds[1]);
        ::close(saved);
        return false;
    }
    detach_thread(thread);
#ifdef F_SETNOSIGPIPE
    // XNU fails a write blocked in the pipe with EPIPE when finish_writes restores the descriptor.
    (void)::fcntl(fds[1], F_SETNOSIGPIPE, 1);
#endif
    const bool redirected = ::dup2(fds[1], ::fileno(stream)) >= 0;
    ::close(fds[1]);
    if (!redirected) { ::close(saved); return false; }
    state_ = std::move(state);
    saved_ = saved;
    stream_ = stream;
    return true;
}

StreamForwarder::~StreamForwarder() {
    if (saved_ >= 0) (void)finish_writes(std::chrono::steady_clock::now());
}

bool StreamForwarder::finish_writes(std::chrono::steady_clock::time_point deadline) {
    if (saved_ < 0) return true;
    const int fd = ::fileno(stream_);
    // The blocking flush runs detached; its completion wait uses the shared deadline.
    auto flush = std::make_shared<Flush>();
    flush->stream = stream_;
    auto* owner = new (std::nothrow) std::shared_ptr<Flush>(flush);
    ThreadHandle thread;
    bool ok = owner != nullptr && start_thread_with_stack(ThreadKind::Service, std::size_t{64} << 10, &StreamForwarder::flush, owner, thread);
    if (ok) {
        detach_thread(thread);
        std::unique_lock lock(flush->mutex);
        ok = flush->ready.wait_until(lock, deadline, [&flush] { return flush->done; }) && flush->ok;
        if (!flush->done) flush_ = flush;
    } else {
        delete owner;
    }
    if (::dup2(saved_, fd) < 0) { ::close(fd); ok = false; }
    ::close(saved_);
    saved_ = -1;
    return ok;
}

bool StreamForwarder::drain(std::span<StreamForwarder> streams, std::chrono::milliseconds bound) {
    const auto deadline = std::chrono::steady_clock::now() + bound;
    bool ok = true;
    for (StreamForwarder& stream : streams) if (!stream.finish_writes(deadline)) ok = false;
    for (StreamForwarder& stream : streams) {
        if (!stream.flush_) continue;
        const auto flush = stream.flush_;
        std::unique_lock lock(flush->mutex);
        if (!flush->ready.wait_until(lock, deadline, [&flush] { return flush->done; })) ok = false;
        if (flush->done) stream.flush_.reset();
    }
    for (StreamForwarder& stream : streams) {
        if (!stream.state_) continue;
        const auto state = stream.state_;
        std::unique_lock lock(state->mutex);
        if (!state->ready.wait_until(lock, deadline, [&state] { return state->done; }) || !state->ok) ok = false;
        if (state->done) stream.state_.reset();
    }
    return ok;
}

}  // namespace jage::platform::posix
