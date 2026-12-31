// The C++ heap of jage and the player on macOS (manual 04, "Large blocks"), in an executable of its own: it links their operator new.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <new>
#include <sstream>
#include <string>
#include <vector>

#include <mach/mach.h>
#include <mach/mach_vm.h>

#include "jage/platform/large_blocks.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"

namespace p = jage::platform;

namespace {
constexpr std::size_t kMiB = std::size_t{1} << 20;
using Block = std::vector<std::uint8_t>;
// a block the compiler may not leave out with its new and delete
const void* volatile g_seen = nullptr;

// the regions the system keeps for the blocks' addresses
std::size_t regions() {
    std::size_t n = 0;
    for (mach_vm_address_t at = 0;;) {
        mach_vm_size_t size = 0;
        natural_t depth = 0;
        vm_region_submap_info_data_64_t info{};
        mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
        if (::mach_vm_region_recurse(::mach_task_self(), &at, &size, &depth, reinterpret_cast<vm_region_recurse_info_t>(&info), &count) != KERN_SUCCESS) return n;
        n += info.user_tag == VM_MEMORY_APPLICATION_SPECIFIC_1 ? 1 : 0;
        at += size;
    }
}

bool none_waits() {
    const jage::test::HangDeadline deadline(60);
    while (p::large_blocks().waiting_bytes != 0 && deadline.open()) p::sleep_ns(20'000'000);
    return p::large_blocks().waiting_bytes == 0;
}
}  // namespace

// Bug: macOS' allocator keeps freed large blocks and the process goes on counting them: after a world's textures were read, over 1 GB.
JAGE_TEST(large_blocks, freed_blocks_leave_the_footprint) {
    const std::uint64_t live = p::large_blocks().live_bytes, before = p::resident_bytes();
    std::uint64_t full = 0;
    for (std::size_t mib = 4; mib <= 24; mib += 4) {
        std::vector<Block> blocks;
        for (std::uint8_t i = 1; i <= 10; ++i) blocks.emplace_back(mib * kMiB, i);
        full = std::max(full, p::resident_bytes());
        JAGE_CHECK(p::large_blocks().live_bytes >= live + 10 * mib * kMiB);
        for (std::uint8_t i = 1; i <= 10; ++i) JAGE_CHECK(blocks[i - 1u].front() == i && blocks[i - 1u].back() == i);
    }
    JAGE_CHECK(none_waits());
    const std::uint64_t after = p::resident_bytes();
    std::printf("    footprint %.0f MB, full %.0f MB, freed %.0f MB\n", static_cast<double>(before) / 1e6, static_cast<double>(full) / 1e6, static_cast<double>(after) / 1e6);
    JAGE_CHECK(p::large_blocks().live_bytes == live && full >= before + 240 * kMiB && after <= before + 16 * kMiB);
}

JAGE_TEST(large_blocks, a_block_freed_just_now_serves_the_next_one_and_its_rest_goes_on_waiting) {
    JAGE_CHECK(none_waits());
    {
        const Block a(8 * kMiB, 1);
        g_seen = a.data();
    }
    const p::LargeBlocks freed = p::large_blocks();
    JAGE_CHECK(freed.waiting_bytes == 8 * kMiB);
    const Block b(3 * kMiB, 2), c(5 * kMiB, 3);
    const p::LargeBlocks taken = p::large_blocks();
    JAGE_CHECK(taken.reused == freed.reused + 2 && taken.waiting_bytes == 0 && c.data() == b.data() + 3 * kMiB);
    JAGE_CHECK(b.back() == 2 && c.front() == 3);
}

// The system's C++ library frees and takes blocks of a string this executable made, and the other way round.
JAGE_TEST(large_blocks, blocks_cross_the_systems_library_and_threads) {
    const std::uint64_t live = p::large_blocks().live_bytes;
    {
        std::string text(2 * kMiB, 'a');
        for (int i = 0; i < 6; ++i) text.append(text.substr(0, kMiB)).insert(1, "b");
        std::ostringstream out;
        for (int i = 0; i < 4; ++i) out << text;
        const std::string all = std::move(out).str();
        JAGE_CHECK(all.size() == 4 * text.size() && p::large_blocks().live_bytes > live);
        std::unique_ptr<Block> made;
        jage::test::Thread([&] { made = std::make_unique<Block>(6 * kMiB, std::uint8_t{7}); }).join();
        JAGE_CHECK(made != nullptr && made->back() == 7);
        jage::test::Thread([&] { made.reset(); }).join();
        JAGE_CHECK(made == nullptr);
    }
    JAGE_CHECK(p::large_blocks().live_bytes == live);
}

// The system joins no two mappings itself: without that every freed block left a region behind.
JAGE_TEST(large_blocks, freed_addresses_are_few_regions) {
    { const Block first(kMiB, 1); g_seen = first.data(); }
    JAGE_CHECK(none_waits());
    const std::size_t before = regions();
    std::vector<Block> held;
    for (std::size_t i = 0; i < 1500; ++i) {
        Block b((1 + i % 3) * kMiB, 1);
        g_seen = b.data();
        if (i % 100 == 0) held.push_back(std::move(b));
        if (i % 250 == 249) JAGE_CHECK(none_waits());  // so that new addresses are taken
    }
    const std::size_t with = regions();
    held.clear();
    JAGE_CHECK(none_waits());
    std::printf("    %zu regions before, %zu with 15 blocks held, %zu with none\n", before, with, regions());
    JAGE_CHECK(before != 0 && with <= before + 30 && regions() <= before);
}

JAGE_TEST(large_blocks, alignment_and_the_limit_of_the_size) {
    const std::uint64_t taken = p::large_blocks().taken;
    struct alignas(4096) Page { std::uint8_t bytes[4096]; };
    const auto pages = std::make_unique<Page[]>(512);
    g_seen = pages.get();
    JAGE_CHECK(reinterpret_cast<std::uintptr_t>(pages.get()) % 4096 == 0 && p::large_blocks().taken == taken + 1);
    const std::unique_ptr<std::uint8_t[]> small(new std::uint8_t[p::kLargeBlock - 1]);
    g_seen = small.get();
    JAGE_CHECK(small != nullptr && p::large_blocks().taken == taken + 1);
    // more than the system has: refused as before, by the heap
    JAGE_CHECK(p::take_large_block(std::size_t{1} << 60) == nullptr);
    std::uint8_t outside = 0;
    JAGE_CHECK(!p::give_large_block(&outside) && !p::give_large_block(nullptr));
}

JAGE_TEST(large_blocks, eight_threads_keep_their_bytes) {
    const std::uint64_t live = p::large_blocks().live_bytes;
    std::atomic<int> wrong{0};
    std::vector<jage::test::Thread> threads;
    for (unsigned t = 0; t < 8; ++t)
        threads.emplace_back([t, &wrong] {
            std::vector<Block> held(4);
            for (unsigned i = 0; i < 200; ++i) {
                Block& b = held[i % 4];
                const auto mark = static_cast<std::uint8_t>(t * 31 + i);
                if (!b.empty() && (b.front() != b.back() || b[b.size() / 2] != b.front())) ++wrong;
                b = Block((1 + (t * 7 + i * 5) % 9) * kMiB + i, mark);
            }
        });
    for (jage::test::Thread& t : threads) t.join();
    JAGE_CHECK(wrong == 0 && p::large_blocks().live_bytes == live && none_waits());
}
