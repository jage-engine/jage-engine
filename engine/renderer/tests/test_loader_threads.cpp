// The loader threads and the texture store's hand-over: whose turn it is, and what a loaded texture holds.
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cmath>
#include <cstdio>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "../src/loader_threads.hpp"
#include "../src/made_texture.hpp"
#include "jage/assets/image.hpp"
#include "jage/assets/texture.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/gpu.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "free_memory.hpp"
#include "texture_texels.hpp"

namespace rn = jage::renderer;
namespace r = jage::rhi;

namespace {
std::vector<jage::assets::Image> checker(std::uint32_t side, std::uint32_t seed) {
    jage::assets::Image top;
    top.width = top.height = side;
    top.srgb = true;
    top.pixels.resize(std::size_t{side} * side * 4);
    for (std::size_t i = 0; i < top.pixels.size(); ++i) top.pixels[i] = i % 4 == 3 ? 255 : static_cast<std::uint8_t>((i / 4 * 7 + i / 4 / side * 13 + seed * 31) & 255);
    return jage::assets::build_mips(top, jage::assets::TextureRole::Color, 0);
}
struct Gate {
    std::mutex mutex;
    std::condition_variable moved;
    bool open = false;
    void pass() { std::unique_lock lock(mutex); moved.wait(lock, [this] { return open; }); }
    void let() { { const std::lock_guard lock(mutex); open = true; } moved.notify_all(); }
};
// Keeps which files it was asked for ahead of their reads, one entry a call.
struct AskedTree final : jage::platform::MountedTree {
    mutable std::mutex mutex;
    mutable std::vector<std::vector<std::string>> calls;
    bool read(std::string_view, std::vector<std::uint8_t>&) const override { return false; }
    bool stat(std::string_view, jage::platform::FileInfo&) const override { return false; }
    bool list(std::string_view, std::vector<jage::platform::FileInfo>&) const override { return false; }
    std::size_t read_ahead_files(std::span<const std::string> paths, std::uint64_t, std::span<std::uint64_t> asked) const override {
        const std::lock_guard lock(mutex);
        calls.emplace_back(paths.begin(), paths.end());
        std::ranges::fill(asked, std::uint64_t{1});
        return paths.size();
    }
};
}  // namespace

JAGE_TEST(streamedassets, new_coarse_parts_and_a_newly_near_body_pass_queued_fine_bodies) {
    auto device = jage::test::try_create_native_device("loader-ranks", true);
    if (!jage::test::require_graphics_device(device, "the loader ranks")) return;
    Gate first, others;
    std::mutex mutex;
    std::vector<int> order, parts(21);
    std::atomic<unsigned> held{0}, finished{0};
    {
        rn::LoaderThreads loaders(*device);
        std::vector<int> holders(loaders.queue_width());
        JAGE_CHECK(!holders.empty());
        if (holders.empty()) return;
        for (auto& h : holders) loaders.run(&h, [&, one = &h == holders.data()](auto*, auto) {
            ++held;
            (one ? first : others).pass();
        });
        for (const jage::test::HangDeadline limit; held.load() < holders.size() && limit.open();) jage::platform::sleep_ns(200'000);
        JAGE_CHECK(held.load() == holders.size());
        const auto record = [&](int id) {
            return [&, id](auto*, auto) {
                const std::lock_guard lock(mutex);
                order.push_back(id);
                ++finished;
            };
        };
        for (unsigned i = 0; i < 20; ++i)
            loaders.run(&parts[i], record(static_cast<int>(i)), {}, rn::LoaderThreads::Detail{0, 0.005 * i});
        loaders.run(&parts[20], record(20));
        loaders.rank(&parts[9], {255, 0.3});
        loaders.rank(&parts[2], {0, 0.15});
        loaders.rank(&parts[18], {0, 0.14});
        loaders.apply_ranks();
        first.let();
        for (const jage::test::HangDeadline limit; finished.load() < parts.size() && limit.open();) jage::platform::sleep_ns(200'000);
        others.let();
    }
    JAGE_CHECK(order.size() == 21 && order[0] == 20 && order[1] == 9 && order[2] == 2 && order[3] == 19 && order.back() == 0);
}

// A part somebody waits for goes ahead of the ones queued before it, whose turn comes in the order they were given.
JAGE_TEST(streamedassets, a_part_somebody_waits_for_goes_ahead_of_the_queue) {
    const std::unique_ptr<r::Device> device = jage::test::try_create_native_device("loader-threads", true);
    if (!jage::test::require_graphics_device(device, "the loader threads")) return;
    Gate gate;
    std::mutex mutex;
    std::vector<int> order;
    std::vector<int> parts(40);
    std::atomic<std::uint32_t> held{0};
    std::size_t threads = 0;
    {
        rn::LoaderThreads loaders(*device);
        std::vector<int> holders(threads = loaders.queue_width());
        for (int& h : holders) loaders.run(&h, [&](rn::LoadUploads::Batch* batch, rn::LoadUploads::Wait) { JAGE_CHECK(batch != nullptr); held.fetch_add(1); gate.pass(); });
        for (int i = 0; i < 40; ++i) {
            parts[static_cast<std::size_t>(i)] = i;
            loaders.run(&parts[static_cast<std::size_t>(i)], [&, i](rn::LoadUploads::Batch*, rn::LoadUploads::Wait wait) {
                JAGE_CHECK((wait == rn::LoadUploads::Wait::First) == (i == 31 || i == 7));
                const std::lock_guard lock(mutex);
                order.push_back(i);
            });
        }
        loaders.first(&parts[31]);
        loaders.first(&parts[7]);
        loaders.first(&parts[31]);
        gate.let();
    }
    JAGE_CHECK(held.load() == threads && order.size() == 40);
    const auto place = [&](int part) { return std::find(order.begin(), order.end(), part) - order.begin(); };
    std::printf("    part 31 went %td., part 7 %td. of 40\n", place(31) + 1, place(7) + 1);
    JAGE_CHECK(place(31) < static_cast<std::ptrdiff_t>(2 * threads) && place(7) < static_cast<std::ptrdiff_t>(2 * threads));
}

// The width follows what comes out: a simulated disk that gives the most to three loaders, one that gives more to each, one that gives to one what it
// gives to all, and parts that only compute.
JAGE_TEST(streamedassets, as_many_loaders_work_as_give_the_most) {
    struct Machine { const char* name; std::function<double(double)> gives; double computes; double least_share, least, most; };
    const Machine machines[] = {{"best with three", [](double n) { return n <= 3 ? n / 3 : 3 / n; }, 0.05, 0.75, 2, 5},
                                {"more with each", [](double n) { return n / 15; }, 0.05, 0.75, 11, 15},
                                {"no more than one takes", [](double) { return 1.0; }, 0.05, 0.95, 1, 5},
                                {"computing", [](double n) { return n / 15; }, 0.9, 0.95, 14, 15}};
    for (const Machine& m : machines) {
        rn::LoadWidth width(15);
        double now = 1e9, work = 0, lanes = 0;
        constexpr int kParts = 6000;
        for (int i = 0; i < kParts; ++i) {
            const double size = 0.2 + 1.6 * ((i * 7919 % 1000) / 1000.0), loaders = width.lanes();
            const bool small = i / 400 % 2 != 0;  // meshes, then pictures
            const double cost = (small ? 4e6 : 2e7) * size, took = cost / m.gives(loaders);
            now += took;
            work += cost;
            lanes += loaders;
            const double wall = took * loaders;
            width.ended({static_cast<std::int64_t>(wall), static_cast<std::int64_t>(wall * m.computes), static_cast<std::uint64_t>((small ? 2e4 : 1e6) * size), 1}, static_cast<std::int64_t>(now));
        }
        const double share = work / (now - 1e9), mean = lanes / kParts;
        std::printf("    %s: %.0f %% of the most, %.1f of 15 loaders in the mean\n", m.name, 100 * share, mean);
        JAGE_CHECK(share >= m.least_share && mean >= m.least && mean <= m.most);
    }
}

// The files of every part that waits for a loader are asked of the mounted tree in one call, in their order and each once.
JAGE_TEST(streamedassets, what_waits_for_a_loader_is_asked_of_the_packs_in_one_call) {
    const std::unique_ptr<r::Device> device = jage::test::try_create_native_device("loader-asks", true);
    if (!jage::test::require_graphics_device(device, "the loader threads")) return;
    const jage::test::TempDir dir("loader-asks");
    const auto tree = std::make_shared<AskedTree>();
    jage::platform::mount(dir.path(), tree);
    std::vector<std::string> files;
    std::atomic<int> ran{0};
    {
        Gate gate;
        rn::LoaderThreads loaders(*device);
        std::vector<int> holders(loaders.queue_width()), parts(holders.size());  // one holder a thread
        std::atomic<std::size_t> held{0};
        for (int& h : holders) loaders.run(&h, [&](rn::LoadUploads::Batch*, rn::LoadUploads::Wait) { held.fetch_add(1); gate.pass(); });
        for (const jage::test::HangDeadline deadline; held.load() != holders.size() && deadline.open();) jage::platform::sleep_ns(200'000);
        JAGE_CHECK(held.load() == holders.size());
        for (std::size_t i = 0; i < parts.size(); ++i) {
            files.push_back("picture_" + std::to_string(i));
            loaders.run(&parts[i], [&](rn::LoadUploads::Batch*, rn::LoadUploads::Wait) { ran.fetch_add(1); }, {jage::platform::join(dir.path(), files.back())});
        }
        gate.let();
    }
    jage::platform::unmount(dir.path());
    std::printf("    %zu files in %zu calls\n", files.size(), tree->calls.size());
    JAGE_CHECK(ran.load() == static_cast<int>(files.size()) && tree->calls.size() == 1 && tree->calls.front() == files);
}

// A finished part's copies are on their way before its thread takes the next part; a frame thread's wait for an open one is counted.
JAGE_TEST(streamedassets, a_finished_part_waits_for_no_other_parts_work) {
    const std::unique_ptr<r::Device> device = jage::test::try_create_native_device("loader-submits", true);
    if (!jage::test::require_graphics_device(device, "a part's copies")) return;
    const rn::TextureStore store(*device);
    Gate gate;
    std::vector<rn::MadeTexture> made(24);
        std::atomic<std::size_t> left{made.size()};
    rn::LoaderThreads loaders(*device);
    std::vector<int> others(2 * loaders.queue_width());
    for (rn::MadeTexture& m : made)
        loaders.run(&m, [&](rn::LoadUploads::Batch* batch, rn::LoadUploads::Wait wait) {
            rn::TextureStore::TextureLevels levels;
            if (batch != nullptr && store.levels_of(checker(32, 1), levels)) m = rn::MadeTexture(store, store.load(*batch, levels, wait));
            left.fetch_sub(1);
        });
    for (int& o : others) loaders.run(&o, [&](rn::LoadUploads::Batch*, rn::LoadUploads::Wait) { gate.pass(); });
    const auto open = [&] { return std::count_if(made.begin(), made.end(), [](const rn::MadeTexture& m) { return m.ticket().state() == rn::UploadState::Open; }); };
    const std::int64_t began = jage::platform::monotonic_ns();
    while ((left.load() != 0 || open() != 0) && jage::platform::monotonic_ns() - began < 5'000'000'000) jage::platform::sleep_ns(200'000);
    const std::size_t unmade = left.load();
    const auto kept = unmade == 0 ? open() : 0;
    gate.let();
    JAGE_CHECK(unmade == 0 && kept == 0);

    rn::LoadUploads::Batch batch(*loaders.uploads());
    JAGE_CHECK(batch.reserve(64).valid());
    const rn::LoadUploads::Ticket ticket = batch.ticket();
    jage::core::reset_frame_load_waits();
    std::thread other([&] { jage::platform::sleep_ns(2'000'000); (void)batch.submit(); });
    {
        const jage::core::FrameThread frame("a test's frame");
        loaders.wait(ticket);
    }
    other.join();
    JAGE_CHECK(ticket.ended() && jage::core::frame_load_waits().count > 0);
}

// Textures of more than three times the free memory are made by the loader threads while no frame passes, and hold every texel of their images.
JAGE_TEST(streamedassets, loader_threads_make_textures_that_hold_their_images) {
    const std::unique_ptr<r::Device> device = jage::test::try_create_native_device("loaded-textures", true);
    if (!jage::test::require_graphics_device(device, "loaded textures")) return;
    constexpr std::uint32_t kTextures = 40, kSide = 1024, kImages = 4;
    constexpr std::uint64_t kFree = std::uint64_t{64} << 20;
    const jage::test::FreeMemory free(kFree);
    rn::TextureStore store(*device);
    rn::LoaderThreads loaders(*device);
    std::vector<rn::TextureStore::LoadedTexture> made(kTextures);
    std::atomic<std::uint32_t> left{kTextures};
    const std::uint64_t frame = device->frame_index();
    for (std::uint32_t i = 0; i < kTextures; ++i)
        loaders.run(&made[i], [&, i](rn::LoadUploads::Batch* batch, rn::LoadUploads::Wait wait) {
            const std::vector<jage::assets::Image> mips = checker(kSide, i % kImages);
            rn::TextureStore::TextureLevels levels;
            if (batch != nullptr && store.levels_of(mips, levels)) made[i] = store.load(*batch, levels, wait);
            left.fetch_sub(1);
        });
    for (const jage::test::HangDeadline deadline; left.load() != 0 && deadline.open();) jage::platform::sleep_ns(200'000);
    JAGE_CHECK(left.load() == 0);
    if (left.load() != 0) return;
    for (const rn::TextureStore::LoadedTexture& t : made) loaders.wait(t.ticket);
    const rn::LoadUploads::Stats stats = loaders.uploads()->stats();
    std::printf("    %u textures, %.1f MB copied in %llu batches, %.1f MB on their way at most\n", kTextures, static_cast<double>(stats.completed_bytes) / 1e6,
                static_cast<unsigned long long>(stats.completed_batches), static_cast<double>(stats.peak) / 1e6);
    JAGE_CHECK(device->frame_index() == frame && stats.failed_batches == 0 && stats.completed_bytes > 3 * kFree && stats.peak <= kFree);
    device->begin_frame();
    std::set<std::uint32_t> places;
    for (std::uint32_t i = 0; i < kTextures; ++i) {
        JAGE_CHECK(made[i].ticket.state() == rn::UploadState::Done && store.takes(made[i]));
        loaders.uploads()->order_frame(made[i].ticket);
        places.insert(store.hand_over("loaded/" + std::to_string(i), std::move(made[i])));
    }
    store.end_hand_over();
    device->end_frame();
    JAGE_CHECK(places.size() == kTextures && !places.contains(0));
    std::size_t wrong = 0;
    for (std::uint32_t i = 0; i < kTextures; i += i < kImages ? 1 : 7) {
        const std::vector<jage::assets::Image> mips = checker(kSide, i % kImages);
        const r::TextureHandle texture = store.texture("loaded/" + std::to_string(i));
        for (std::uint32_t mip = 0; mip < mips.size(); ++mip) if (jage::renderer_test::texels(*device, texture, mip, kSide >> mip, kSide >> mip) != mips[mip].pixels) ++wrong;
    }
    JAGE_CHECK(wrong == 0 && store.image_bytes() == std::uint64_t{kTextures} * store.image_bytes_of("loaded/0") && device->gpu_errors() == 0);
}

// Bug: an offered texture stayed its maker's too, so it went with the maker while the store drew from it.
JAGE_TEST(streamedassets, an_offered_texture_stays_when_its_maker_goes) {
    const std::unique_ptr<r::Device> device = jage::test::try_create_native_device("offered-texture", true);
    if (!jage::test::require_graphics_device(device, "an offered texture")) return;
    rn::TextureStore store(*device);
    rn::LoaderThreads loaders(*device);
    const std::vector<jage::assets::Image> mips = checker(32, 1);
    auto made = std::make_unique<rn::MadeTexture>();
    std::atomic<bool> ended{false};
    loaders.run(made.get(), [&](rn::LoadUploads::Batch* batch, rn::LoadUploads::Wait wait) {
        rn::TextureStore::TextureLevels levels;
        if (batch != nullptr && store.levels_of(mips, levels)) *made = rn::MadeTexture(store, store.load(*batch, levels, wait));
        ended.store(true);
    });
    for (const jage::test::HangDeadline deadline; !ended.load() && deadline.open();) jage::platform::sleep_ns(200'000);
    JAGE_CHECK(ended.load() && made->valid());
    if (!ended.load() || !made->valid()) return;
    loaders.wait(made->ticket());
    device->begin_frame();
    loaders.uploads()->order_frame(made->ticket());
    store.offer("offered", made->take());
    JAGE_CHECK(!made->valid() && store.find_offered("offered") != 0);
    made.reset();
    store.end_hand_over();
    device->end_frame();
    const r::TextureHandle texture = store.texture("offered");
    JAGE_CHECK(device->alive(texture));
    if (device->alive(texture)) JAGE_CHECK(jage::renderer_test::texels(*device, texture, 0, 32, 32) == mips[0].pixels && device->gpu_errors() == 0);
}
