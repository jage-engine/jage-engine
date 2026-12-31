// The allocation watch (manual 02, "Allocation watch"): what it counts between two marks, and what it says where it cannot.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "jage/test/alloc.hpp"
#include "jage/test/test.hpp"

namespace ta = jage::test_alloc;

#if defined(JAGE_TEST_ALLOC_LIBRARY)
extern "C" void* jage_alloc_library_block(std::size_t n);
extern "C" void jage_alloc_library_release(void* p);
#endif

namespace {
// where the test's blocks escape to, so the compiler may not elide their allocations
std::atomic<const void*> g_sink{nullptr};
void keep(const void* p) { g_sink.store(p, std::memory_order_relaxed); }
}  // namespace

JAGE_TEST(alloc, counts_and_bytes_between_two_marks) {
    if (!ta::counts()) {
        std::printf("    %s: skipped\n", ta::not_counted());
        return;
    }
    ta::start();
    const ta::Allocations none = ta::stop();
    ta::start();
    auto one = std::make_unique<std::uint64_t>(7);
    auto many = std::make_unique<char[]>(100);
    std::vector<std::uint32_t> values(1000);
    keep(one.get());
    keep(many.get());
    keep(values.data());
    const ta::Allocations some = ta::stop();
    auto after = std::make_unique<std::uint64_t>(8);
    const ta::Allocations later = ta::Allocations{ta::count.load(), ta::bytes.load()};
    std::printf("    nothing between the marks: %llu allocations; three: %llu allocations of %llu bytes\n", static_cast<unsigned long long>(none.count),
                static_cast<unsigned long long>(some.count), static_cast<unsigned long long>(some.bytes));
    JAGE_CHECK(none.count == 0 && none.bytes == 0);
    JAGE_CHECK(some.count == 3 && some.bytes == sizeof(std::uint64_t) + 100 + 1000 * sizeof(std::uint32_t));
    JAGE_CHECK(later.count == some.count && later.bytes == some.bytes);  // nothing counts after the second mark
    JAGE_CHECK(*one == 7 && many != nullptr && values.size() == 1000 && *after == 8);
}

// Bug: the aligned forms were not replaced, so a block of an over-aligned type passed a zero-allocation test.
JAGE_TEST(alloc, over_aligned_blocks_are_counted) {
    if (!ta::counts()) {
        std::printf("    %s: skipped\n", ta::not_counted());
        return;
    }
    struct alignas(64) Wide {
        std::uint8_t lanes[64];
    };
    ta::start();
    auto one = std::make_unique<Wide>();
    auto row = std::make_unique<Wide[]>(4);
    keep(one.get());
    keep(row.get());
    const ta::Allocations got = ta::stop();
    std::printf("    one 64-byte aligned block and a row of four: %llu allocations of %llu bytes\n", static_cast<unsigned long long>(got.count),
                static_cast<unsigned long long>(got.bytes));
    JAGE_CHECK(got.count == 2 && got.bytes == 5 * sizeof(Wide));
    JAGE_CHECK(reinterpret_cast<std::uintptr_t>(one.get()) % 64 == 0 && reinterpret_cast<std::uintptr_t>(row.get()) % 64 == 0);
}

// The process total holds every thread's allocations, the caller's share only its own: another thread allocates between the marks.
JAGE_TEST(alloc, the_callers_thread_has_its_own_totals) {
    if (!ta::counts()) {
        std::printf("    %s: skipped\n", ta::not_counted());
        return;
    }
    std::atomic<int> step{0};
    jage::test::Thread other([&] {
        step.store(1);
        while (step.load() != 2) std::this_thread::yield();
        auto block = std::make_unique<char[]>(500);
        keep(block.get());
        step.store(3);
    });
    while (step.load() != 1) std::this_thread::yield();
    ta::start();
    auto mine = std::make_unique<std::uint64_t>(1);
    keep(mine.get());
    step.store(2);
    while (step.load() != 3) std::this_thread::yield();
    const ta::Allocations got = ta::stop();
    other.join();
    std::printf("    the process: %llu allocations of %llu bytes; the calling thread: %llu of %llu\n", static_cast<unsigned long long>(got.count),
                static_cast<unsigned long long>(got.bytes), static_cast<unsigned long long>(got.thread_count), static_cast<unsigned long long>(got.thread_bytes));
    JAGE_CHECK(got.count == 2 && got.bytes == sizeof(std::uint64_t) + 500);
    JAGE_CHECK(got.thread_count == 1 && got.thread_bytes == sizeof(std::uint64_t));
}

// Bug: a validation layer's allocations on the frame thread counted as the renderer's own.
JAGE_TEST(alloc, a_shared_librarys_allocations_are_not_the_executables_own) {
    if (!ta::counts()) {
        std::printf("    %s: skipped\n", ta::not_counted());
        return;
    }
    ta::start();
    auto mine = std::make_unique<std::uint64_t>(1);
    std::string text(100, 'x');  // grown by the C++ runtime's own code on the executable's behalf
    keep(mine.get());
    keep(text.data());
#if defined(JAGE_TEST_ALLOC_LIBRARY)
    void* foreign = jage_alloc_library_block(64);
    keep(foreign);
#endif
    const ta::Allocations got = ta::stop();
#if defined(JAGE_TEST_ALLOC_LIBRARY)
    jage_alloc_library_release(foreign);
    const std::uint64_t library = 1;
#else
    const std::uint64_t library = 0;
#endif
    std::printf("    the calling thread: %llu allocations, %llu of them the executable's own\n", static_cast<unsigned long long>(got.thread_count),
                static_cast<unsigned long long>(got.thread_own_count));
    JAGE_CHECK(got.thread_count == 2 + library && got.thread_own_count == 2);
    JAGE_CHECK(*mine == 1 && text.size() == 100);
}
