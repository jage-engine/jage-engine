// The chunk bakes' fan-out: jobs while the pool runs, plain threads otherwise (manual 05, "Plain threads and the pool").
#include "jage/streaming/parallel.hpp"

#include <algorithm>
#include <atomic>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/thread.hpp"
#include "jage/schema/schema.hpp"

namespace jage::streaming {
namespace {

struct Fan {
    const std::function<void(std::size_t)>* body = nullptr;
    std::size_t n = 0;
    std::string name;
    std::atomic<std::size_t> next{0};
};

void fan_run(void* arg) {
    auto& f = *static_cast<Fan*>(arg);
    platform::set_current_thread_name(f.name.c_str());
    const jobs::BesidePool own;  // a pool may start while the chunks bake
    for (std::size_t i = f.next.fetch_add(1); i < f.n; i = f.next.fetch_add(1)) (*f.body)(i);
}

}  // namespace

void for_each_chunk(std::size_t n, unsigned workers, std::string_view thread_name, const std::function<void(std::size_t)>& body) {
    if (n == 0) return;
    const schema::OwnerJoin join;  // the caller waits for every bake: their schema reads need no scope
    if (jobs::started()) {
        jobs::Counter done;
        jobs::ParallelForDesc d;
        d.name = thread_name;
        d.subsystem = "streaming";
        d.count = n;
        d.batch = 1;
        d.signal = &done;
        d.top_level = true;
        d.fn = [&body](std::size_t begin, std::size_t end) { for (std::size_t i = begin; i < end; ++i) body(i); };
        jobs::parallel_for(std::move(d));
        jobs::wait(done);
        return;
    }
    Fan fan;
    fan.body = &body;
    fan.n = n;
    fan.name = std::string(thread_name);
    const unsigned want = workers != 0 ? workers : platform::usable_threads();
    const unsigned w = static_cast<unsigned>(std::min<std::size_t>(want, n));
    std::vector<platform::ThreadHandle> threads(w - 1);
    unsigned started = 0;
    for (platform::ThreadHandle& h : threads) if (platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, &fan_run, &fan, h)) ++started;
    if (started + 1 < w) core::emit(core::Severity::Warning, "streaming", std::string(thread_name) + " runs on fewer threads than asked: a thread did not start");
    fan_run(&fan);
    for (platform::ThreadHandle& h : threads) if (h.joinable) platform::join_thread(h);
}

}  // namespace jage::streaming
