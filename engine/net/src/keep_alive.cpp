#include <chrono>
#include <condition_variable>
#include <mutex>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/net/transport.hpp"
#include "jage/platform/thread.hpp"

namespace jage::net {
namespace {

struct Watch {
    std::mutex changes;  // held over a start and a join, so two of them never meet
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<std::pair<void*, void (*)(void*)>> ends;  // a client or a server and its keep_alive
    bool stop = false;
    platform::ThreadHandle thread;
};

Watch& watch() {
    static Watch& w = *new Watch();  // never destroyed: the thread may outlive the statics at the process's end
    return w;
}

#if !defined(__EMSCRIPTEN__)
constexpr std::chrono::milliseconds kPeriod{100};
constexpr std::size_t kStackBytes = std::size_t{1} << 20;

void run(void*) {
    platform::set_current_thread_name("net-keep-alive");
    Watch& w = watch();
    std::unique_lock lock(w.mutex);
    while (!w.wake.wait_for(lock, kPeriod, [&] { return w.stop; }))
        for (const auto& [end, keep] : w.ends) keep(end);
}
#endif

}  // namespace

KeepAlive::KeepAlive(Client& client) : end_(&client) {
    start([](void* end) { static_cast<Client*>(end)->keep_alive(); });
}
KeepAlive::KeepAlive(Server& server) : end_(&server) {
    start([](void* end) { static_cast<Server*>(end)->keep_alive(); });
}

void KeepAlive::start(void (*keep)(void*)) {
    Watch& w = watch();
    const std::lock_guard change(w.changes);
    {
        const std::lock_guard lock(w.mutex);
        w.ends.emplace_back(end_, keep);
        if (w.thread.joinable) return;
        w.stop = false;
    }
#if !defined(__EMSCRIPTEN__)
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, kStackBytes, &run, nullptr, w.thread))
        core::emit(core::Severity::Warning, "net", "the keep-alive thread did not start: a client or a host whose main thread stands loses its connections");
#endif
}

KeepAlive::~KeepAlive() {
    Watch& w = watch();
    const std::lock_guard change(w.changes);
    {
        const std::lock_guard lock(w.mutex);
        std::erase_if(w.ends, [&](const auto& e) { return e.first == end_; });
        if (!w.ends.empty() || !w.thread.joinable) return;
        w.stop = true;
    }
    w.wake.notify_all();
    platform::join_thread(w.thread);
}

}  // namespace jage::net
