// Rerunnable benchmark of the scripting ABI's type queries, alone and from eight threads at once (manual 03, "Reading definitions").
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "jage/schema/schema.hpp"
#include "jage/scripting/scripting.hpp"

namespace {

namespace sc = jage::scripting;
namespace s = jage::schema;

struct Probe { float v = 1.0f; };

using Query = std::uint64_t (*)(std::uint64_t);
std::uint64_t size_of(std::uint64_t t) { return sc::api().type_size(t); }
std::uint64_t align_of(std::uint64_t t) { return sc::api().type_align(t); }
std::uint64_t layout_of(std::uint64_t t) { return sc::api().type_layout(t); }

// On the calling thread: the owner's calls, which every game call on the simulation thread takes.
double owner_call_ns(Query q, std::uint64_t type, int calls) {
    std::uint64_t sum = 0;
    const auto a = std::chrono::steady_clock::now();
    for (int k = 0; k < calls; ++k) sum += q(type + (sum & 0u));
    const auto b = std::chrono::steady_clock::now();
    if (sum == 1) std::printf(" ");
    return std::chrono::duration<double, std::nano>(b - a).count() / calls;
}

double per_call_ns(Query q, std::uint64_t type, unsigned threads, int calls) {
    std::atomic<unsigned> ready{0};
    std::atomic<bool> go{false};
    std::vector<double> ns(threads, 0.0);
    std::vector<std::thread> pool;
    for (unsigned i = 0; i < threads; ++i)
        pool.emplace_back([&, i] {
            ready.fetch_add(1);
            while (!go.load()) std::this_thread::yield();
            std::uint64_t sum = 0;
            const auto a = std::chrono::steady_clock::now();
            for (int k = 0; k < calls; ++k) sum += q(type + (sum & 0u));
            const auto b = std::chrono::steady_clock::now();
            ns[i] = std::chrono::duration<double, std::nano>(b - a).count() / calls;
            if (sum == 1) std::printf(" ");
        });
    while (ready.load() != threads) std::this_thread::yield();
    go.store(true);
    for (std::thread& t : pool) t.join();
    double total = 0.0;
    for (const double v : ns) total += v;
    return total / threads;
}

}  // namespace

int main() {
    static std::vector<std::string> names;
    for (int i = 0; i < 400; ++i) names.push_back("AbiBenchProbe" + std::to_string(i));
    for (const std::string& n : names)
        (void)s::register_type(s::declare<Probe>(n, 1, true, false, [](s::Builder<Probe>& b) {
            b.internal();
            JAGE_FIELD(v);
        }, {}));
    const std::uint64_t first = s::types().front()->hash;
    const std::uint64_t middle = s::find_type("AbiBenchProbe200")->hash;
    s::set_owner_thread();
    std::printf("jage_abi_bench: %zu types registered; ns per call, mean over the threads; the owner is the main thread\n", s::types().size());
    const struct { const char* name; Query q; } queries[] = {{"type_size", &size_of}, {"type_align", &align_of}, {"type_layout", &layout_of}};
    for (int run = 1; run <= 3; ++run)
        for (const auto& [name, q] : queries)
            std::printf("run %d %-11s first type: owner %.1f, 1 thread %.1f, 8 threads %.1f | 200th type: owner %.1f, 1 thread %.1f, 8 threads %.1f\n", run, name,
                        owner_call_ns(q, first, 20'000'000), per_call_ns(q, first, 1, 20'000'000), per_call_ns(q, first, 8, 5'000'000), owner_call_ns(q, middle, 1'000'000),
                        per_call_ns(q, middle, 1, 1'000'000), per_call_ns(q, middle, 8, 500'000));
    return 0;
}
