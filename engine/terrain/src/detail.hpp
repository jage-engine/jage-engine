#pragma once
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <type_traits>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/thread.hpp"

namespace jage::terrain::detail {

// Runs body(i) for i in [0, n) on `workers` threads (0: every CPU the process may use), the calling one among them; returns the count used.
template <class Body>
unsigned parallel_for(std::size_t n, unsigned workers, Body&& body) {
    struct Task {
        std::remove_reference_t<Body>* body;
        std::size_t n;
        std::atomic<std::size_t> next{0};
    } task{&body, n};
    unsigned w = workers != 0 ? workers : platform::usable_threads();
    w = static_cast<unsigned>(std::min<std::size_t>(w, std::max<std::size_t>(1, n)));
    const auto run = [](void* arg) {
        auto& t = *static_cast<Task*>(arg);
        platform::set_current_thread_name("jage-terrain");
        for (std::size_t i = t.next.fetch_add(1); i < t.n; i = t.next.fetch_add(1)) (*t.body)(i);
    };
    std::vector<platform::ThreadHandle> threads(w - 1);
    unsigned started = 0;
    for (platform::ThreadHandle& h : threads) if (platform::start_thread_with_stack(platform::ThreadKind::Work, platform::kJobWorkerStackBytes, run, &task, h)) ++started;
    if (started + 1 < w) core::emit(core::Severity::Warning, "terrain", "the terrain work runs on fewer threads than asked: a thread did not start");
    run(&task);
    for (platform::ThreadHandle& h : threads) if (h.joinable) platform::join_thread(h);
    return started + 1;
}

}  // namespace jage::terrain::detail
