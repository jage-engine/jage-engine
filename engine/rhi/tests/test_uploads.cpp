// Creates with data (manual 08, "Creates with data"): no wait for the GPU, the batch ahead of every submit, staging bounded and reclaimed.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/process.hpp"
#include "jage/rhi/frame_uploads.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/test/rhi.hpp"
#include "jage/test/start.hpp"
#include "jage/test/test.hpp"
#include "jage/test/timing.hpp"
#include "pausable_device.hpp"

#if defined(__APPLE__)
#include "../src/metal/metal_faults.hpp"
#endif
#if defined(_WIN32)
#include "../src/d3d12/d3d12_adapter.hpp"
#include "../src/d3d12/d3d12_faults.hpp"
#endif
#if defined(JAGE_RHI_VULKAN)
#include "flat_shader.hpp"
#include "jage/rhi/shader_code.hpp"
#include "../src/vulkan/device_vulkan.hpp"
#include "../src/vulkan/vulkan_faults.hpp"
#endif

namespace r = jage::rhi;

namespace {

std::vector<std::uint8_t> upload_bytes(std::size_t n, std::uint32_t seed) {
    std::vector<std::uint8_t> v(n);
    for (std::size_t i = 0; i < n; ++i) v[i] = static_cast<std::uint8_t>((i * 197u + seed * 89u + (i >> 9)) & 0xFFu);
    return v;
}

// The devices the cases run on: the native one and, in a build with the Vulkan device, that one too; validation on.
std::vector<std::unique_ptr<r::Device>> upload_devices() {
    std::vector<std::unique_ptr<r::Device>> out;
    r::DeviceDesc dd;
    dd.validation = true;
    if (std::unique_ptr<r::Device> d = jage::test::try_create_native_device(dd); d != nullptr) out.push_back(std::move(d));
#if defined(JAGE_RHI_VULKAN)
    if (jage::test::forced_gles_class() == r::DeviceClass::None && (out.empty() || out.front()->capabilities().backend != r::Backend::Vulkan)) {
        r::DeviceDesc vd;
        vd.backend = r::Backend::Vulkan;
        vd.prefer_native = false;
        vd.validation = true;
        if (std::unique_ptr<r::Device> d = jage::test::try_create_native_device(vd); d != nullptr) out.push_back(std::move(d));
    }
#endif
    (void)jage::test::require_graphics_device(!out.empty(), "RHI upload tests");
    return out;
}

std::string backend_of(const r::Device& d) { return std::string(r::backend_name(d.capabilities().backend)); }

constexpr std::string_view kGlesNoHold = "the GL device replays submits on its own thread and has no fault hook that holds one";
constexpr std::string_view kGlesNoBatch = "the GL device has no upload batches: a create's bytes go to its thread with the create (manual 08, \"OpenGL ES device\")";
// True after one line on the OpenGL ES device, which the case's subject is not part of, for `reason`.
bool not_on_gles(const r::Device& d, std::string_view reason) {
    if (d.capabilities().backend != r::Backend::Gles) return false;
    std::printf("    gles: skipped, %.*s\n", static_cast<int>(reason.size()), reason.data());
    return true;
}

// The backend's fault hook holds the next graphics submit on the GPU until release_hold signals from the CPU; false: no hook.
bool hold_next_graphics_submit(const r::Device& d) {
    switch (d.capabilities().backend) {
#if defined(__APPLE__)
        case r::Backend::Metal: r::metal_faults::hold_next_graphics_submit(); return true;
#endif
#if defined(_WIN32)
        case r::Backend::D3D12: r::d3d12_faults::hold_next_graphics_submit(); return true;
#endif
#if defined(JAGE_RHI_VULKAN)
        case r::Backend::Vulkan: r::vulkan_faults::hold_next_graphics_submit(); return true;
#endif
        default: return false;
    }
}
void release_hold(const r::Device& d) {
    switch (d.capabilities().backend) {
#if defined(__APPLE__)
        case r::Backend::Metal: r::metal_faults::release_held_queue(); break;
#endif
#if defined(_WIN32)
        case r::Backend::D3D12: r::d3d12_faults::release_held_queue(); break;
#endif
#if defined(JAGE_RHI_VULKAN)
        case r::Backend::Vulkan: r::vulkan_faults::release_held_queue(); break;
#endif
        default: break;
    }
}

// Two Device buffers of `bytes` the busy list copies back and forth `copies` times.
struct Busy {
    r::BufferHandle a, b;
    r::CommandList* list = nullptr;
    std::uint64_t bytes = 0;
};
Busy make_busy(r::Device& d, std::uint64_t bytes) {
    Busy busy;
    busy.bytes = bytes;
    r::BufferDesc bd;
    bd.size = bytes;
    bd.usage = r::BufferUsage::CopySource | r::BufferUsage::CopyDest;
    bd.name = "upload-busy";
    busy.a = d.create_buffer(bd);
    busy.b = d.create_buffer(bd);
    busy.list = d.create_command_list(r::QueueType::Graphics, "upload-busy");
    return busy;
}
std::uint64_t submit_busy(r::Device& d, Busy& busy, std::uint32_t copies, r::QueryPoolHandle stamps = {}) {
    busy.list->begin();
    if (stamps.valid()) busy.list->write_timestamp(stamps, 0);
    const r::BufferBarrier start[] = {{busy.a, r::ResourceState::Common, r::ResourceState::CopySource}, {busy.b, r::ResourceState::Common, r::ResourceState::CopyDest}};
    busy.list->barrier({}, start);
    for (std::uint32_t i = 0; i < copies; ++i) {
        const bool forth = i % 2 == 0;
        busy.list->copy_buffer(forth ? busy.a : busy.b, 0, forth ? busy.b : busy.a, 0, busy.bytes);
        const r::BufferBarrier swap[] = {{forth ? busy.a : busy.b, r::ResourceState::CopySource, r::ResourceState::CopyDest}, {forth ? busy.b : busy.a, r::ResourceState::CopyDest, r::ResourceState::CopySource}};
        busy.list->barrier({}, swap);
    }
    const bool a_source = copies % 2 == 0;
    const r::BufferBarrier end[] = {{busy.a, a_source ? r::ResourceState::CopySource : r::ResourceState::CopyDest, r::ResourceState::Common},
                                    {busy.b, a_source ? r::ResourceState::CopyDest : r::ResourceState::CopySource, r::ResourceState::Common}};
    busy.list->barrier({}, end);
    if (stamps.valid()) busy.list->write_timestamp(stamps, 1);
    busy.list->end();
    r::CommandList* const lists[] = {busy.list};
    return d.submit(r::QueueType::Graphics, lists);
}
void destroy_busy(r::Device& d, Busy& busy) {
    d.destroy_command_list(busy.list);
    d.destroy(busy.a);
    d.destroy(busy.b);
}

// Mip 0 of an RGBA8 texture in `state`, read on `queue` and left in `state`; tightly packed rows.
std::vector<std::uint8_t> read_texture(r::Device& d, r::TextureHandle t, std::uint32_t w, std::uint32_t h, r::ResourceState state, r::QueueType queue = r::QueueType::Graphics) {
    const std::uint32_t row = w * 4, pitch = r::texture_copy_pitch(row);
    r::BufferDesc rd;
    rd.size = static_cast<std::uint64_t>(pitch) * h;
    rd.memory = r::MemoryKind::Readback;
    rd.usage = r::BufferUsage::CopyDest;
    rd.name = "upload-readback";
    const r::BufferHandle rb = d.create_buffer(rd);
    r::CommandList* list = d.create_command_list(queue, "upload-read");
    list->begin();
    if (queue != r::QueueType::Copy) {
        const r::TextureBarrier to[] = {{t, state, r::ResourceState::CopySource}};
        list->barrier(to, {});
    }
    list->copy_texture_to_buffer(t, r::TextureRegion{}, rb, 0, pitch);
    if (queue != r::QueueType::Copy) {
        const r::TextureBarrier back[] = {{t, r::ResourceState::CopySource, state}};
        list->barrier(back, {});
    }
    list->end();
    r::CommandList* const lists[] = {list};
    d.wait(queue, d.submit(queue, lists));
    std::vector<std::uint8_t> out(static_cast<std::size_t>(row) * h);
    if (const auto* mapped = static_cast<const std::uint8_t*>(d.map(rb)); mapped != nullptr)
        for (std::uint32_t y = 0; y < h; ++y) std::memcpy(out.data() + static_cast<std::size_t>(y) * row, mapped + static_cast<std::size_t>(y) * pitch, row);
    d.unmap(rb);
    d.destroy_command_list(list);
    d.destroy(rb);
    return out;
}

// A Device buffer in the Common state read on `queue`.
std::vector<std::uint8_t> read_buffer(r::Device& d, r::BufferHandle b, std::uint64_t size, r::QueueType queue = r::QueueType::Graphics) {
    r::BufferDesc rd;
    rd.size = size;
    rd.memory = r::MemoryKind::Readback;
    rd.usage = r::BufferUsage::CopyDest;
    rd.name = "upload-readback";
    const r::BufferHandle rb = d.create_buffer(rd);
    r::CommandList* list = d.create_command_list(queue, "upload-read");
    list->begin();
    list->copy_buffer(b, 0, rb, 0, size);
    list->end();
    r::CommandList* const lists[] = {list};
    d.wait(queue, d.submit(queue, lists));
    std::vector<std::uint8_t> out(static_cast<std::size_t>(size));
    if (const auto* mapped = static_cast<const std::uint8_t*>(d.map(rb)); mapped != nullptr) std::memcpy(out.data(), mapped, out.size());
    d.unmap(rb);
    d.destroy_command_list(list);
    d.destroy(rb);
    return out;
}

// the closed-gate, failed-batch and lost-device cases read these: Metal and D3D12 only
[[maybe_unused]] std::string g_upload_log;
[[maybe_unused]] void collect_upload_errors(const jage::core::Diagnostic& d, void*) {
    if (d.severity < jage::core::Severity::Error) return;
    g_upload_log += std::string(d.message) + "\n";
    std::printf("    [%.*s] %.*s\n", static_cast<int>(d.subsystem.size()), d.subsystem.data(), static_cast<int>(d.message.size()), d.message.data());
}
[[maybe_unused]] std::size_t count_in(const std::string& text, std::string_view what) {
    std::size_t n = 0;
    for (std::size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + what.size())) ++n;
    return n;
}

}  // namespace

// Creates with data while the graphics queue is held by the backend's fault hook, so it cannot finish early on any GPU: the queue stays
// below the busy value, the frame's thread waited for nothing, and both read back their bytes in that frame and the next.
JAGE_TEST(reference, create_with_data_returns_while_the_queue_is_busy) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        if (not_on_gles(d, kGlesNoHold)) continue;
        Busy busy = make_busy(d, std::uint64_t{64} << 20);
        const std::vector<std::uint8_t> texels = upload_bytes(256 * 256 * 4, 1), words = upload_bytes(65536, 2);
        r::TextureDesc td;
        td.width = td.height = 256;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource;
        td.name = "upload-busy-texture";
        r::BufferDesc bd;
        bd.size = words.size();
        bd.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
        bd.name = "upload-busy-buffer";
        d.begin_frame();
        const bool held = hold_next_graphics_submit(d);
        const std::uint64_t busy_value = submit_busy(d, busy, 8);
        const r::TextureHandle tex = d.create_texture(td, texels);
        const r::BufferHandle buf = d.create_buffer(bd, words);
        const std::uint64_t completed = d.completed_value(r::QueueType::Graphics);
        const r::FrameStats made = d.frame_stats();
        if (held) release_hold(d);
        const bool same_frame = read_texture(d, tex, 256, 256, r::ResourceState::CopyDest) == texels && read_buffer(d, buf, words.size()) == words;
        d.end_frame();
        d.begin_frame();
        const bool next_frame = read_texture(d, tex, 256, 256, r::ResourceState::CopyDest) == texels && read_buffer(d, buf, words.size()) == words;
        d.end_frame();
        d.wait_idle();
        std::printf("    %s: the graphics queue %s, at %llu of the busy value %llu after both creates; gpu waits %u, creates with data %u; equal in the frame %s, in the next %s\n",
                    backend_of(d).c_str(), held ? "held" : "not held (no hook)", static_cast<unsigned long long>(completed), static_cast<unsigned long long>(busy_value),
                    made.gpu_waits, made.creates_with_data, same_frame ? "yes" : "no", next_frame ? "yes" : "no");
        JAGE_CHECK(tex.valid() && buf.valid());
        JAGE_CHECK(held && completed < busy_value);
        JAGE_CHECK(made.gpu_waits == 0 && made.creates_with_data == 2);
        JAGE_CHECK(same_frame && next_frame && d.gpu_errors() == 0);
        d.destroy(tex);
        d.destroy(buf);
        destroy_busy(d, busy);
    }
}

// Bug: the card was through with the empty list before the thread asked for it, so the injected wait blocked nothing and none was counted.
JAGE_TEST(reference, the_injected_gpu_wait_is_counted_although_the_thread_asks_late) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        if (not_on_gles(d, kGlesNoHold)) continue;
        d.begin_frame();
        bool reached = false;
        std::uint64_t waited = 0;
        r::inject_gpu_wait(d, [&](std::uint64_t value) {
            waited = value;
            // the card gets 200 ms for the empty list, which takes it microseconds
            for (int ms = 0; ms < 200 && !reached; ++ms) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                reached = d.completed_value(r::QueueType::Graphics) >= value;
            }
        });
        const std::uint64_t completed = d.completed_value(r::QueueType::Graphics);
        const std::uint32_t waits = d.frame_stats().gpu_waits;
        d.end_frame();
        const std::uint64_t next = d.submit(r::QueueType::Graphics, {});
        jage::test::HangDeadline deadline(10.0);
        while (d.completed_value(r::QueueType::Graphics) < next && deadline.open()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const bool ran = d.completed_value(r::QueueType::Graphics) >= next;
        std::printf("    %s: the list was %s when the thread asked, GPU waits counted %u, the next submit %s\n", backend_of(d).c_str(),
                    reached ? "finished" : "not finished", waits, ran ? "ran" : "stayed held for 10 s");
        if (!ran) release_hold(d);
        d.wait_idle();
        JAGE_CHECK(!reached && waits == 1 && completed >= waited && ran && d.gpu_errors() == 0);
    }
}

// A hold released before any submit took it holds nothing: the next graphics submit runs at once, so a hold cannot leak into the next case.
JAGE_TEST(reference, a_hold_released_before_any_submit_holds_nothing) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        if (not_on_gles(d, kGlesNoHold)) continue;
        Busy busy = make_busy(d, 4096);
        const bool held = hold_next_graphics_submit(d);
        if (held) release_hold(d);
        const std::uint64_t value = submit_busy(d, busy, 2);
        jage::test::HangDeadline deadline(10.0);
        while (d.completed_value(r::QueueType::Graphics) < value && deadline.open()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const bool ran = d.completed_value(r::QueueType::Graphics) >= value;
        if (!ran) release_hold(d);
        d.wait_idle();
        std::printf("    %s: hold %s and released before any submit; the next submit %s\n", backend_of(d).c_str(), held ? "armed" : "not armed (no hook)",
                    ran ? "ran at once" : "stayed held until released again after 10 s");
        JAGE_CHECK(held && ran && d.gpu_errors() == 0);
        destroy_busy(d, busy);
    }
}

// Resolving either a completed pool or an in-flight pool while a later submit is held returns immediately without waiting on the GPU.
JAGE_TEST(reference, resolve_timestamps_while_a_submit_is_held_returns_at_once_with_no_wait) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        if (not_on_gles(d, kGlesNoHold)) continue;
        if (!d.capabilities().timestamps) continue;
        const r::QueryPoolHandle pool_done = d.create_query_pool(2);
        const r::QueryPoolHandle pool_held = d.create_query_pool(2);
        r::CommandList* done_cl = d.create_command_list(r::QueueType::Graphics, "ts-done");
        r::CommandList* held_cl = d.create_command_list(r::QueueType::Graphics, "ts-held");
        done_cl->begin();
        done_cl->write_timestamp(pool_done, 0);
        done_cl->write_timestamp(pool_done, 1);
        done_cl->end();
        r::CommandList* const done_lists[] = {done_cl};
        const std::uint64_t v_done = d.submit(r::QueueType::Graphics, done_lists);
        d.wait(r::QueueType::Graphics, v_done);

        d.begin_frame();
        const bool held = hold_next_graphics_submit(d);
        held_cl->begin();
        held_cl->write_timestamp(pool_held, 0);
        held_cl->write_timestamp(pool_held, 1);
        held_cl->end();
        r::CommandList* const held_lists[] = {held_cl};
        const std::uint64_t v_held = d.submit(r::QueueType::Graphics, held_lists);

        std::atomic<bool> finished{false};
        std::atomic<bool> watchdog_fired{false};
        std::thread watchdog([&] {
            const auto start = std::chrono::steady_clock::now();
            while (!finished.load(std::memory_order_acquire)) {
                if (std::chrono::steady_clock::now() - start >= std::chrono::seconds(2)) {
                    watchdog_fired.store(true, std::memory_order_release);
                    if (held) release_hold(d);
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });

        std::uint64_t done_ns[2] = {0, 0};
        std::uint64_t held_ns[2] = {1, 1};
        const auto t0 = std::chrono::steady_clock::now();
        const bool done_ok = d.resolve_timestamps(pool_done, done_ns);
        const bool held_ok = d.resolve_timestamps(pool_held, held_ns);
        const double elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const std::uint64_t completed = d.completed_value(r::QueueType::Graphics);
        const r::FrameStats stats = d.frame_stats();

        finished.store(true, std::memory_order_release);
        if (watchdog.joinable()) watchdog.join();
        if (held && !watchdog_fired.load(std::memory_order_acquire)) release_hold(d);
        d.end_frame();
        d.wait_idle();

        std::uint64_t after_ns[2] = {0, 0};
        const bool after_ok = d.resolve_timestamps(pool_held, after_ns);
        std::printf("    %s: resolve while held took %.2f ms (watchdog=%s); done=%s (%llu..%llu), held=%s (%llu..%llu), after=%s (%llu..%llu); completed=%llu/%llu gpu_waits=%u\n",
                    backend_of(d).c_str(), elapsed_ms, watchdog_fired.load() ? "yes" : "no",
                    done_ok ? "ok" : "no", static_cast<unsigned long long>(done_ns[0]), static_cast<unsigned long long>(done_ns[1]),
                    held_ok ? "ok" : "no", static_cast<unsigned long long>(held_ns[0]), static_cast<unsigned long long>(held_ns[1]),
                    after_ok ? "ok" : "no", static_cast<unsigned long long>(after_ns[0]), static_cast<unsigned long long>(after_ns[1]),
                    static_cast<unsigned long long>(completed), static_cast<unsigned long long>(v_held), stats.gpu_waits);

        JAGE_CHECK(held && !watchdog_fired.load());
        JAGE_CHECK(completed < v_held && stats.gpu_waits == 0);
        JAGE_CHECK(done_ok && done_ns[0] != 0 && done_ns[1] >= done_ns[0]);
        JAGE_CHECK(!held_ok || (held_ns[0] == 0 && held_ns[1] == 0));
        JAGE_CHECK(d.capabilities().backend != r::Backend::Vulkan || !held_ok);
        JAGE_CHECK(after_ok && after_ns[0] != 0 && after_ns[1] >= after_ns[0]);
        JAGE_CHECK(d.gpu_errors() == 0);

        d.destroy_command_list(held_cl);
        d.destroy_command_list(done_cl);
        d.destroy(pool_held);
        d.destroy(pool_done);
    }
}

// Bug: a D3D12 copy list writes no timestamp, and an index it was asked to stamp kept the ticks an earlier graphics list left there.
JAGE_TEST(reference, an_index_a_copy_list_stamps_never_reads_the_ticks_of_an_earlier_list) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        if (!d.capabilities().timestamps) continue;
        const r::QueryPoolHandle pool = d.create_query_pool(2);
        r::CommandList* graphics_cl = d.create_command_list(r::QueueType::Graphics, "ts-graphics");
        r::CommandList* copy_cl = d.create_command_list(r::QueueType::Copy, "ts-copy");
        graphics_cl->begin();
        graphics_cl->write_timestamp(pool, 0);
        graphics_cl->write_timestamp(pool, 1);
        graphics_cl->end();
        r::CommandList* const graphics_lists[] = {graphics_cl};
        d.wait(r::QueueType::Graphics, d.submit(r::QueueType::Graphics, graphics_lists));
        std::uint64_t before[2] = {0, 0};
        const bool before_ok = d.resolve_timestamps(pool, before);
        copy_cl->begin();
        copy_cl->write_timestamp(pool, 0);
        copy_cl->write_timestamp(pool, 1);
        copy_cl->end();
        r::CommandList* const copy_lists[] = {copy_cl};
        d.wait(r::QueueType::Copy, d.submit(r::QueueType::Copy, copy_lists));
        d.wait_idle();
        std::uint64_t after[2] = {0, 0};
        const bool after_ok = d.resolve_timestamps(pool, after);
        std::printf("    %s: graphics list %llu..%llu, copy list %s %llu..%llu\n", backend_of(d).c_str(), static_cast<unsigned long long>(before[0]), static_cast<unsigned long long>(before[1]),
                    after_ok ? "ok" : "no", static_cast<unsigned long long>(after[0]), static_cast<unsigned long long>(after[1]));
        JAGE_CHECK(before_ok && before[0] != 0 && before[1] >= before[0]);
        // the copy list's pair is its own (later than the graphics list's) or no reading at all
        JAGE_CHECK(!after_ok || (after[0] == 0 && after[1] == 0) || (after[0] >= before[1] && after[1] >= after[0]));
        JAGE_CHECK(d.gpu_errors() == 0);
        d.destroy_command_list(copy_cl);
        d.destroy_command_list(graphics_cl);
        d.destroy(pool);
    }
}

// Device::frame_gpu_span bounds real GPU work, merges multi-queue submits without CPU gaps, latches its consumer gate per frame and never waits while held.
JAGE_TEST(reference, frame_gpu_span_reports_work_after_completion_and_never_waits_while_held) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        if ((d.capabilities().backend == r::Backend::Vulkan || d.capabilities().backend == r::Backend::D3D12) && d.capabilities().timestamps) JAGE_CHECK(d.capabilities().frame_gpu_span);
        if (!d.capabilities().frame_gpu_span) continue;
        Busy busy = make_busy(d, 4u << 20);
        // No consumer active at begin_frame: every backend must report no span and 0 ns.
        {
            d.begin_frame();
            const std::uint64_t frame_off = d.frame_index();
            (void)submit_busy(d, busy, 1);
            d.end_frame();
            d.wait_idle();
            std::uint64_t off_ns = 1;
            const bool off_ok = d.frame_gpu_span(frame_off, off_ns);
            JAGE_CHECK(!off_ok && off_ns == 0);
        }
        // Enabling a consumer mid-frame leaves that frame off (no partial span); the next frame latches on.
        {
            d.begin_frame();
            const std::uint64_t frame_mid_on = d.frame_index();
            (void)submit_busy(d, busy, 1);
            d.set_frame_gpu_span_enabled(true);
            (void)submit_busy(d, busy, 1);
            d.end_frame();
            d.wait_idle();
            std::uint64_t mid_on_ns = 1;
            const bool mid_on_ok = d.frame_gpu_span(frame_mid_on, mid_on_ns);
            JAGE_CHECK(!mid_on_ok && mid_on_ns == 0);

            d.begin_frame();
            const std::uint64_t frame_mid_off = d.frame_index();
            (void)submit_busy(d, busy, 1);
            d.set_frame_gpu_span_enabled(false);
            (void)submit_busy(d, busy, 1);
            d.end_frame();
            d.wait_idle();
            std::uint64_t mid_off_ns = 0;
            const bool mid_off_ok = d.frame_gpu_span(frame_mid_off, mid_off_ns);
            JAGE_CHECK(mid_off_ok && mid_off_ns > 0);

            d.begin_frame();
            const std::uint64_t frame_after_off = d.frame_index();
            (void)submit_busy(d, busy, 1);
            d.end_frame();
            d.wait_idle();
            std::uint64_t after_off_ns = 1;
            const bool after_off_ok = d.frame_gpu_span(frame_after_off, after_off_ns);
            JAGE_CHECK(!after_off_ok && after_off_ns == 0);
        }

        r::FrameGpuSpanScope span_scope(d);
        const r::QueryPoolHandle inner_pool = d.capabilities().timestamps ? d.create_query_pool(4) : r::QueryPoolHandle{};
        const auto submit_timed_busy = [&](r::CommandList* cl, r::QueueType queue, std::uint32_t q0, std::uint32_t copies) {
            cl->begin();
            if (inner_pool.valid()) cl->write_timestamp(inner_pool, q0);
            const r::BufferBarrier start[] = {{busy.a, r::ResourceState::Common, r::ResourceState::CopySource},
                                              {busy.b, r::ResourceState::Common, r::ResourceState::CopyDest}};
            cl->barrier({}, start);
            for (std::uint32_t i = 0; i < copies; ++i) {
                const bool forth = i % 2 == 0;
                cl->copy_buffer(forth ? busy.a : busy.b, 0, forth ? busy.b : busy.a, 0, busy.bytes);
                const r::BufferBarrier swap[] = {{forth ? busy.a : busy.b, r::ResourceState::CopySource, r::ResourceState::CopyDest},
                                                 {forth ? busy.b : busy.a, r::ResourceState::CopyDest, r::ResourceState::CopySource}};
                cl->barrier({}, swap);
            }
            const bool a_source = copies % 2 == 0;
            const r::BufferBarrier end[] = {{busy.a, a_source ? r::ResourceState::CopySource : r::ResourceState::CopyDest, r::ResourceState::Common},
                                            {busy.b, a_source ? r::ResourceState::CopyDest : r::ResourceState::CopySource, r::ResourceState::Common}};
            cl->barrier({}, end);
            if (inner_pool.valid()) cl->write_timestamp(inner_pool, q0 + 1u);
            cl->end();
            r::CommandList* const lists[] = {cl};
            return d.submit(queue, lists);
        };

        d.begin_frame();
        const std::uint64_t frame_done = d.frame_index();
        (void)submit_timed_busy(busy.list, r::QueueType::Graphics, 0, 4);
        d.end_frame();
        d.wait_idle();
        std::uint64_t inner_ns[4] = {};
        const bool inner_ok = inner_pool.valid() && d.resolve_timestamps(inner_pool, inner_ns);
        const std::uint64_t inner_dur = (inner_ok && inner_ns[1] > inner_ns[0]) ? inner_ns[1] - inner_ns[0] : 0;

        d.begin_frame();
        const std::uint64_t frame_held = d.frame_index();
        const bool held = hold_next_graphics_submit(d);
        const std::uint64_t v_held = submit_busy(d, busy, 2);

        std::atomic<bool> finished{false};
        std::atomic<bool> watchdog_fired{false};
        std::thread watchdog([&] {
            const auto start = std::chrono::steady_clock::now();
            while (!finished.load(std::memory_order_acquire)) {
                if (std::chrono::steady_clock::now() - start >= std::chrono::seconds(2)) {
                    watchdog_fired.store(true, std::memory_order_release);
                    if (held) release_hold(d);
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        });

        std::uint64_t done_ns = 0, held_ns = 1;
        const auto t0 = std::chrono::steady_clock::now();
        const bool done_ok = d.frame_gpu_span(frame_done, done_ns);
        const bool held_ok = d.frame_gpu_span(frame_held, held_ns);
        const double elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        const std::uint64_t completed = d.completed_value(r::QueueType::Graphics);
        const r::FrameStats stats = d.frame_stats();

        finished.store(true, std::memory_order_release);
        if (watchdog.joinable()) watchdog.join();
        if (held && !watchdog_fired.load(std::memory_order_acquire)) release_hold(d);
        d.end_frame();
        d.wait_idle();

        std::uint64_t after_ns = 0;
        const bool after_ok = d.frame_gpu_span(frame_held, after_ns);

        r::CommandList* compute_cl = d.create_command_list(r::QueueType::Compute, "span-compute");
        r::CommandList* copy_cl = d.create_command_list(r::QueueType::Copy, "span-copy");
        d.begin_frame();
        const std::uint64_t frame_multi = d.frame_index();
        const auto wall0 = std::chrono::steady_clock::now();
        const std::uint64_t v_g = submit_timed_busy(busy.list, r::QueueType::Graphics, 0, 4);
        d.wait(r::QueueType::Graphics, v_g);
        const auto gap0 = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        const auto gap1 = std::chrono::steady_clock::now();
        const std::uint64_t v_c = submit_timed_busy(compute_cl, r::QueueType::Compute, 2, 4);
        d.wait(r::QueueType::Compute, v_c);
        const auto wall1 = std::chrono::steady_clock::now();
        d.end_frame();
        d.wait_idle();
        std::uint64_t multi_ns = 0;
        const bool multi_ok = d.frame_gpu_span(frame_multi, multi_ns);
        std::uint64_t multi_q[4] = {};
        const bool multi_q_ok = inner_pool.valid() && d.resolve_timestamps(inner_pool, multi_q);
        const std::uint64_t dur_g = (multi_q_ok && multi_q[1] > multi_q[0]) ? multi_q[1] - multi_q[0] : 0;
        const std::uint64_t dur_c = (multi_q_ok && multi_q[3] > multi_q[2]) ? multi_q[3] - multi_q[2] : 0;
        const std::uint64_t between = (multi_q_ok && multi_q[2] > multi_q[1]) ? multi_q[2] - multi_q[1] : 0;
        const std::uint64_t gap_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(gap1 - gap0).count());
        const std::uint64_t wall_g_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(gap0 - wall0).count());
        const std::uint64_t wall_c_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(wall1 - gap1).count());
        const std::uint64_t wall_ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(wall1 - wall0).count());

        d.begin_frame();
        const std::uint64_t frame_copy = d.frame_index();
        const std::vector<std::uint8_t> init_bytes = upload_bytes(256u << 10, 77);
        r::BufferDesc ud;
        ud.size = init_bytes.size();
        ud.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
        ud.name = "span-upload";
        const r::BufferHandle uploaded = d.create_buffer(ud, init_bytes);
        copy_cl->begin();
        copy_cl->copy_buffer(busy.a, 0, busy.b, 0, busy.bytes);
        copy_cl->end();
        r::CommandList* const copy_lists[] = {copy_cl};
        (void)d.submit(r::QueueType::Copy, copy_lists);
        d.end_frame();
        d.wait_idle();
        std::uint64_t copy_ns = 0;
        const bool copy_ok = d.frame_gpu_span(frame_copy, copy_ns);

        std::printf("    %s: held %.2f ms (watchdog=%s); done=%s (%llu ns, inner=%llu ns), held=%s (%llu ns), after=%s (%llu ns); multi=%s (%llu ns, g=%llu ns, c=%llu ns, sum_wall=%llu ns, gap=%llu ns, wall=%llu ns); copy=%s (%llu ns); completed=%llu/%llu gpu_waits=%u\n",
                    backend_of(d).c_str(), elapsed_ms, watchdog_fired.load() ? "yes" : "no",
                    done_ok ? "ok" : "no", static_cast<unsigned long long>(done_ns), static_cast<unsigned long long>(inner_dur),
                    held_ok ? "ok" : "no", static_cast<unsigned long long>(held_ns),
                    after_ok ? "ok" : "no", static_cast<unsigned long long>(after_ns),
                    multi_ok ? "ok" : "no", static_cast<unsigned long long>(multi_ns),
                    static_cast<unsigned long long>(dur_g), static_cast<unsigned long long>(dur_c),
                    static_cast<unsigned long long>(wall_g_ns + wall_c_ns),
                    static_cast<unsigned long long>(gap_ns), static_cast<unsigned long long>(wall_ns),
                    copy_ok ? "ok" : "no", static_cast<unsigned long long>(copy_ns),
                    static_cast<unsigned long long>(completed), static_cast<unsigned long long>(v_held), stats.gpu_waits);

        JAGE_CHECK(held && !watchdog_fired.load());
        JAGE_CHECK(completed < v_held && stats.gpu_waits == 0);
        JAGE_CHECK(done_ok && done_ns > 0);
        JAGE_CHECK(!inner_pool.valid() || (inner_dur > 0 && done_ns >= inner_dur));
        JAGE_CHECK(!held_ok && held_ns == 0);
        JAGE_CHECK(after_ok && after_ns > 0);
        JAGE_CHECK(multi_ok && multi_ns > 0);
        JAGE_CHECK(!inner_pool.valid() || (dur_g > 0 && dur_c > 0 && multi_ns >= std::max(dur_g, dur_c)));
        JAGE_CHECK(multi_ns <= wall_g_ns + wall_c_ns && multi_ns + gap_ns / 2 < wall_ns);
        // the stamps of two queues are on one clock: the gap between their work lies between them
        JAGE_CHECK(!inner_pool.valid() || (between > 0 && between >= gap_ns / 2 && dur_g + between + dur_c <= wall_ns));
        JAGE_CHECK(uploaded.valid() && copy_ok && copy_ns > 0);
        JAGE_CHECK(d.gpu_errors() == 0);

        d.destroy(uploaded);
        d.destroy_command_list(copy_cl);
        d.destroy_command_list(compute_cl);
        if (inner_pool.valid()) d.destroy(inner_pool);
        destroy_busy(d, busy);
    }
}

// Independent stamps bound the first submission even if the ring loses its pair.
JAGE_TEST(reference, a_frame_with_more_submissions_than_timers_answers_its_whole_gpu_time_or_none) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        if (!d.capabilities().frame_gpu_span || !d.capabilities().timestamps) continue;
        Busy busy = make_busy(d, std::uint64_t{64} << 20), tiny = make_busy(d, 256);
        const r::QueryPoolHandle stamps = d.create_query_pool(2);
        r::FrameGpuSpanScope span_scope(d);
        struct Timed { bool ok = false, empty = false; std::uint64_t ns = 1, longest = 0; };
        const auto frame_of = [&](std::uint32_t small, bool refused) {
            d.begin_frame();
            const std::uint64_t frame = d.frame_index();
            d.wait(r::QueueType::Graphics, submit_busy(d, busy, 32, stamps));
            for (std::uint32_t i = 0; i < small; ++i) d.wait(r::QueueType::Graphics, submit_busy(d, tiny, 1));
#if defined(JAGE_RHI_VULKAN)
            if (refused) {
                r::CommandList* copy = d.create_command_list(r::QueueType::Copy, "refused-copy");
                copy->begin();
                copy->copy_buffer(tiny.a, 0, tiny.b, 0, tiny.bytes);
                copy->end();
                r::CommandList* const lists[] = {copy};
                jage::core::ThreadErrorScope errors;
                r::vulkan_faults::fail_next_copy();
                std::uint64_t value = 0;
                JAGE_CHECK(!d.try_submit(r::QueueType::Copy, lists, value));
                JAGE_CHECK(d.gpu_errors() == 1 && errors.errors() == 1);
                d.destroy_command_list(copy);
            }
#else
            (void)refused;
#endif
            d.end_frame();
            d.wait_idle();
            Timed t;
            t.ok = d.frame_gpu_span(frame, t.ns);
            t.empty = d.frame_gpu_span_empty(frame);
            std::uint64_t own[2] = {};
            if (d.resolve_timestamps(stamps, own) && own[1] > own[0]) t.longest = own[1] - own[0];
            return t;
        };
        const Timed alone = frame_of(0, false), within = frame_of(400, false), many = frame_of(600, false), next = frame_of(0, false);
        JAGE_CHECK(d.gpu_errors() == 0);
        const bool vulkan = d.capabilities().backend == r::Backend::Vulkan;
        const Timed full = vulkan ? frame_of(511, true) : alone;
        const auto text = [](const Timed& t) { return (t.ok ? std::to_string(t.ns) + " ns" : std::string("none")) + " (its own " + std::to_string(t.longest) + ")"; };
        const auto whole = [](const Timed& t) { return t.ok && t.longest > 0 && t.ns >= t.longest; };
        std::printf("    %s: the long submission alone %s, with 400 short ones %s, with 600 %s, the frame after %s, with 511 and a refused one %s\n", backend_of(d).c_str(),
                    text(alone).c_str(), text(within).c_str(), text(many).c_str(), text(next).c_str(), vulkan ? text(full).c_str() : "not run");
        JAGE_CHECK(whole(alone));
        JAGE_CHECK(whole(within));
        JAGE_CHECK(many.longest > 0 && (many.ok ? whole(many) : many.ns == 0));
        JAGE_CHECK(whole(next));
        JAGE_CHECK(whole(full));
#if defined(JAGE_RHI_VULKAN)
        if (vulkan) {
            JAGE_CHECK(!many.ok && many.empty && !next.empty && !full.empty);
            r::VulkanDeviceReport report;
            JAGE_CHECK(r::vulkan_device_report(d, report) && report.validation_messages == 0);
        }
#endif
        d.destroy(stamps);
        destroy_busy(d, tiny);
        destroy_busy(d, busy);
    }
}

// A list on the copy queue reads what a create with data made before its batch was submitted (Metal: a texture; the others: a Device
// buffer, which leaves its batch in Common): the submit on the copy queue waits for the batch on the GPU.
JAGE_TEST(reference, a_submit_on_the_copy_queue_sees_the_batch) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        if (not_on_gles(d, kGlesNoBatch)) continue;
        const bool metal = d.capabilities().backend == r::Backend::Metal;
        const std::vector<std::uint8_t> bytes = upload_bytes(128 * 128 * 4, 3);
        r::TextureHandle tex;
        r::BufferHandle buf;
        if (metal) {
            r::TextureDesc td;
            td.width = td.height = 128;
            td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource;
            td.name = "upload-copy-queue";
            tex = d.create_texture(td, bytes);
        } else {
            r::BufferDesc bd;
            bd.size = bytes.size();
            bd.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource;
            bd.name = "upload-copy-queue";
            buf = d.create_buffer(bd, bytes);
        }
        const r::UploadStats pending = d.upload_stats();
        const std::vector<std::uint8_t> got = metal ? read_texture(d, tex, 128, 128, r::ResourceState::CopyDest, r::QueueType::Copy) : read_buffer(d, buf, bytes.size(), r::QueueType::Copy);
        d.wait_idle();
        std::printf("    %s: %llu bytes pending after the create, read on the copy queue %s\n", backend_of(d).c_str(), static_cast<unsigned long long>(pending.pending_bytes), got == bytes ? "equal" : "different");
        JAGE_CHECK(pending.pending_bytes == bytes.size());
        JAGE_CHECK(got == bytes && d.gpu_errors() == 0);
        if (tex.valid()) d.destroy(tex);
        if (buf.valid()) d.destroy(buf);
    }
}

// Bug: D3D12 moved a texture out of COMMON on a copy list, and its debug layer refused every copy into it; a layer's message fails the case.
JAGE_TEST(reference, a_copy_list_fills_and_reads_a_texture_between_common_barriers) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        constexpr std::uint32_t kSize = 128, kRow = kSize * 4;
        const std::vector<std::uint8_t> bytes = upload_bytes(std::size_t{kRow} * kSize, 11);
        r::TextureDesc td;
        td.width = td.height = kSize;
        td.mips = 2;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
        td.name = "copy-list-texture";
        const r::TextureHandle tex = d.create_texture(td);
        r::BufferDesc bd;
        bd.size = bytes.size();
        bd.memory = r::MemoryKind::Upload;
        bd.usage = r::BufferUsage::CopySource;
        bd.name = "copy-list-from";
        const r::BufferHandle from = d.create_buffer(bd, bytes);
        bd.memory = r::MemoryKind::Readback;
        bd.usage = r::BufferUsage::CopyDest;
        bd.name = "copy-list-to";
        const r::BufferHandle to = d.create_buffer(bd);
        r::CommandList* list = d.create_command_list(r::QueueType::Copy, "copy-list");
        r::CommandList* const lists[] = {list};
        // the whole texture on the way in, one mip on the way out
        list->begin();
        const r::TextureBarrier fill[] = {{tex, r::ResourceState::Common, r::ResourceState::CopyDest}}, filled[] = {{tex, r::ResourceState::CopyDest, r::ResourceState::Common}};
        list->barrier(fill, {});
        list->copy_buffer_to_texture(from, 0, kRow, tex, r::TextureRegion{});
        list->barrier(filled, {});
        list->end();
        d.wait(r::QueueType::Copy, d.submit(r::QueueType::Copy, lists));
        list->begin();
        const r::TextureRange top{0, 1};
        const r::TextureBarrier read[] = {{tex, r::ResourceState::Common, r::ResourceState::CopySource, top}}, done[] = {{tex, r::ResourceState::CopySource, r::ResourceState::Common, top}};
        list->barrier(read, {});
        list->copy_texture_to_buffer(tex, r::TextureRegion{}, to, 0, kRow);
        list->barrier(done, {});
        list->end();
        const std::uint64_t value = d.submit(r::QueueType::Copy, lists);
        d.wait(r::QueueType::Copy, value);
        std::vector<std::uint8_t> copied(bytes.size());
        if (const void* mapped = d.map(to); mapped != nullptr) std::memcpy(copied.data(), mapped, copied.size());
        d.unmap(to);
        d.queue_wait(r::QueueType::Graphics, r::QueueType::Copy, value);
        const std::vector<std::uint8_t> drawn = read_texture(d, tex, kSize, kSize, r::ResourceState::Common);
        std::printf("    %s: read on the copy queue %s, on the graphics queue %s\n", backend_of(d).c_str(), copied == bytes ? "equal" : "different", drawn == bytes ? "equal" : "different");
        JAGE_CHECK(copied == bytes && drawn == bytes && d.gpu_errors() == 0);
        d.destroy_command_list(list);
        d.destroy(tex);
        d.destroy(from);
        d.destroy(to);
    }
}

// Eight threads fill a buffer of their own part by part: while the queue is held no fill waits, the pieces go in one batch, a list submitted
// after them reads every byte, a second round over used ranges too, and the staging pages start over instead of growing.
JAGE_TEST(reference, fills_from_threads_join_the_batch_and_reuse_their_staging) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        constexpr std::uint32_t kThreads = 8, kPieces = 16;
        constexpr std::size_t kPiece = 48 * 1024 + 4;
        r::BufferDesc bd;
        bd.size = std::uint64_t{kThreads} * kPieces * kPiece;
        bd.usage = r::BufferUsage::Vertex | r::BufferUsage::Index | r::BufferUsage::CopySource;
        bd.name = "fill-pieces";
        const r::BufferHandle b = d.create_buffer(bd);
        std::vector<std::uint8_t> want;
        bool equal = true, taken = true;
        const r::UploadStats before = d.upload_stats();
        std::uint64_t batches = 0;
        for (std::uint32_t round = 0; round < 6; ++round) {
            want = upload_bytes(static_cast<std::size_t>(bd.size), 40 + round);
            std::vector<std::thread> threads;
            std::atomic<std::uint32_t> refused{0};
            for (std::uint32_t t = 0; t < kThreads; ++t)
                threads.emplace_back([&, t] {
                    for (std::uint32_t p = 0; p < kPieces; ++p) {
                        const std::size_t at = (std::size_t{t} * kPieces + p) * kPiece;
                        if (!d.fill_buffer(b, at, std::span<const std::uint8_t>(want).subspan(at, kPiece))) refused.fetch_add(1);
                    }
                });
            for (std::thread& t : threads) t.join();
            taken = taken && refused.load() == 0;
            if (round == 0) batches = d.upload_stats().batches - before.batches;
            equal = read_buffer(d, b, bd.size) == want && equal;
        }
        const std::uint64_t errors_before = d.gpu_errors();
        const r::UploadStats after = d.upload_stats();
        std::uint64_t staging = 0;
        for (const r::MemoryUse& u : r::merge_kinds(d.memory_by_name())) if (u.name == "fill-staging") staging += u.bytes;
        std::printf("    %s: %llu fills, %llu batches while filling, bytes %s, %llu KiB of fill staging\n", backend_of(d).c_str(), static_cast<unsigned long long>(after.fills - before.fills),
                    static_cast<unsigned long long>(batches), equal ? "equal" : "different", static_cast<unsigned long long>(staging / 1024));
        JAGE_CHECK(taken && equal && errors_before == 0);
        JAGE_CHECK(after.fills - before.fills == 6 * kThreads * kPieces && batches == 0);
        JAGE_CHECK(staging <= 2 * ((bd.size + (std::uint64_t{4} << 20)) / (std::uint64_t{4} << 20)) * (std::uint64_t{4} << 20));
        d.destroy(b);
        d.wait_idle();
    }
}

JAGE_TEST(reference, a_fill_refuses_a_mapped_buffer_and_a_range_outside) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        const r::BufferHandle own = d.create_buffer({256, r::BufferUsage::Vertex, r::MemoryKind::Device, "fill-own"});
        const r::BufferHandle mapped = d.create_buffer({256, r::BufferUsage::Vertex, r::MemoryKind::Upload, "fill-mapped"});
        const std::vector<std::uint8_t> bytes(64, 7);
        std::uint64_t reported = 0;
        bool past = true, odd = true, map = true;
        {
            const jage::core::ThreadErrorScope errors;
            past = d.fill_buffer(own, 224, bytes);
            odd = d.fill_buffer(own, 2, bytes);
            map = d.fill_buffer(mapped, 0, bytes);
            reported = errors.errors();
        }
        JAGE_CHECK(!past && !odd && !map && reported == 3);
        d.destroy(own);
        d.destroy(mapped);
    }
}

// Eight job threads create textures with data while the frame's thread submits frames that read each one once it exists: every texture
// reads back its bytes, nothing hangs, and the frame's thread waits for the GPU only at its frame pacing.
JAGE_TEST(reference, creates_from_jobs_while_the_frame_thread_submits) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        constexpr std::uint32_t kThreads = 8, kEach = 8, kSize = 64, kPitch = r::texture_copy_pitch(kSize * 4);
        constexpr int kFrames = 200, kMaxFrames = 4000;
        struct Made { r::TextureHandle texture; std::uint32_t seed = 0; r::BufferHandle readback; };
        std::mutex mutex;
        std::vector<Made> made;
        made.reserve(std::size_t{kThreads} * kEach);  // the frame's thread holds elements while the jobs append
        std::vector<std::thread> jobs;
        for (std::uint32_t i = 0; i < kThreads; ++i) {
            jobs.emplace_back([&d, &mutex, &made, i] {
                for (std::uint32_t k = 0; k < kEach; ++k) {
                    const std::uint32_t seed = 10 + i * kEach + k;
                    const std::vector<std::uint8_t> bytes = upload_bytes(std::size_t{kSize} * kSize * 4, seed);
                    r::TextureDesc td;
                    td.width = td.height = kSize;
                    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource;
                    td.name = "upload-job";
                    const r::TextureHandle t = d.create_texture(td, bytes);
                    {
                        std::lock_guard lock(mutex);
                        made.push_back(Made{t, seed, {}});
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(300));
                }
            });
        }
        std::vector<r::CommandList*> ring;
        for (std::uint32_t i = 0; i <= d.frames_in_flight(); ++i) ring.push_back(d.create_command_list(r::QueueType::Graphics, "upload-frame"));
        std::size_t read = 0;
        std::uint64_t frame_waits = 0;
        int frames = 0;
        for (; frames < kMaxFrames && (frames < kFrames || read < std::size_t{kThreads} * kEach); ++frames) {
            d.begin_frame();
            std::vector<Made*> fresh;
            {
                std::lock_guard lock(mutex);
                for (; read < made.size(); ++read) fresh.push_back(&made[read]);
            }
            r::CommandList* list = ring[static_cast<std::size_t>(frames) % ring.size()];
            list->begin();
            for (Made* m : fresh) {
                r::BufferDesc rd;
                rd.size = std::uint64_t{kPitch} * kSize;
                rd.memory = r::MemoryKind::Readback;
                rd.usage = r::BufferUsage::CopyDest;
                rd.name = "upload-job-readback";
                m->readback = d.create_buffer(rd);
                const r::TextureBarrier to[] = {{m->texture, r::ResourceState::CopyDest, r::ResourceState::CopySource}};
                list->barrier(to, {});
                list->copy_texture_to_buffer(m->texture, r::TextureRegion{}, m->readback, 0, kPitch);
            }
            list->end();
            r::CommandList* const lists[] = {list};
            (void)d.submit(r::QueueType::Graphics, lists);
            frame_waits += d.frame_stats().gpu_waits;
            d.end_frame();
            if (frames + 1 == kFrames) {
                for (std::thread& j : jobs) j.join();
                jobs.clear();
            }
        }
        for (std::thread& j : jobs) j.join();
        d.wait_idle();
        std::size_t equal = 0;
        for (const Made& m : made) {
            const std::vector<std::uint8_t> want = upload_bytes(std::size_t{kSize} * kSize * 4, m.seed);
            const auto* mapped = m.readback.valid() ? static_cast<const std::uint8_t*>(d.map(m.readback)) : nullptr;
            bool same = mapped != nullptr;
            for (std::uint32_t y = 0; same && y < kSize; ++y) same = std::memcmp(mapped + std::size_t{y} * kPitch, want.data() + std::size_t{y} * kSize * 4, kSize * 4) == 0;
            if (m.readback.valid()) d.unmap(m.readback);
            equal += same ? 1u : 0u;
        }
        std::printf("    %s: %zu of %zu textures from %u threads read back equal over %d frames; the frame thread's gpu waits %llu\n", backend_of(d).c_str(), equal, made.size(), kThreads, frames,
                    static_cast<unsigned long long>(frame_waits));
        JAGE_CHECK(made.size() == std::size_t{kThreads} * kEach && equal == made.size());
        JAGE_CHECK(frame_waits == 0 && d.gpu_errors() == 0);
        for (const Made& m : made) {
            d.destroy(m.texture);
            if (m.readback.valid()) d.destroy(m.readback);
        }
        for (r::CommandList* l : ring) d.destroy_command_list(l);
    }
}

// 600 MiB of creates with data and no frame, as a loader thread makes them: the bytes of submitted batches stay under the in-flight cap
// plus one request, finished batches are reclaimed during the load, and wait_idle leaves nothing pending or in flight.
JAGE_TEST(reference, a_load_without_frames_keeps_staging_under_the_caps) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        if (not_on_gles(d, kGlesNoBatch)) continue;
        constexpr std::uint32_t kSize = 1024, kCount = 150;
        constexpr std::uint64_t kRequest = std::uint64_t{kSize} * kSize * 4;
        const std::vector<std::uint8_t> bytes = upload_bytes(static_cast<std::size_t>(kRequest), 5);
        r::TextureDesc td;
        td.width = td.height = kSize;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource;
        td.name = "upload-load";
        d.wait_idle();
        const r::UploadStats before = d.upload_stats();
        std::vector<r::TextureHandle> made;
        for (std::uint32_t i = 0; i < kCount; ++i) made.push_back(d.create_texture(td, bytes));
        const r::UploadStats loaded = d.upload_stats();
        const bool last_equal = read_texture(d, made.back(), kSize, kSize, r::ResourceState::CopyDest) == bytes;
        d.wait_idle();
        const r::UploadStats after = d.upload_stats();
        const r::DeviceDesc caps;
        std::size_t valid = 0;
        for (const r::TextureHandle t : made) valid += t.valid() ? 1u : 0u;
        std::printf("    %s: %u creates of %llu bytes; in flight at most %llu (cap %llu), %llu batches, %llu cap waits, %llu bytes reclaimed during the load, %llu pending and %llu in flight after wait_idle\n",
                    backend_of(d).c_str(), kCount, static_cast<unsigned long long>(kRequest), static_cast<unsigned long long>(after.in_flight_peak),
                    static_cast<unsigned long long>(caps.upload_in_flight_cap), static_cast<unsigned long long>(after.batches - before.batches),
                    static_cast<unsigned long long>(after.cap_waits - before.cap_waits), static_cast<unsigned long long>(loaded.reclaimed_bytes - before.reclaimed_bytes),
                    static_cast<unsigned long long>(after.pending_bytes), static_cast<unsigned long long>(after.in_flight_bytes));
        JAGE_CHECK(valid == kCount && last_equal);
        JAGE_CHECK(after.in_flight_peak <= caps.upload_in_flight_cap + kRequest);
        JAGE_CHECK(loaded.reclaimed_bytes > before.reclaimed_bytes);
        JAGE_CHECK(after.pending_bytes == 0 && after.in_flight_bytes == 0 && after.reclaimed_bytes - before.reclaimed_bytes == std::uint64_t{kCount} * kRequest);
        JAGE_CHECK(after.creates_with_data - before.creates_with_data == kCount && d.gpu_errors() == 0);
        for (const r::TextureHandle t : made) if (t.valid()) d.destroy(t);
    }
}

// A texture and a Device buffer destroyed right after their creates, before their batch was submitted: the copies still run, the frames
// after release both, and neither the GPU, the validation layers nor the D3D12 debug layer report anything.
JAGE_TEST(reference, a_texture_destroyed_before_its_copy_is_submitted) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        if (not_on_gles(d, kGlesNoBatch)) continue;
        jage::core::ThreadErrorScope errors;
        const std::uint64_t messages = r::validation_count_in_process().messages;
        const std::vector<std::uint8_t> bytes = upload_bytes(512 * 512 * 4, 6);
        r::TextureDesc td;
        td.width = td.height = 512;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
        td.name = "upload-destroyed";
        r::BufferDesc bd;
        bd.size = bytes.size();
        bd.usage = r::BufferUsage::Vertex;
        bd.name = "upload-destroyed";
        d.begin_frame();
        const r::TextureHandle tex = d.create_texture(td, bytes);
        const r::BufferHandle buf = d.create_buffer(bd, bytes);
        d.destroy(tex);
        d.destroy(buf);
        const r::UploadStats pending = d.upload_stats();
        d.end_frame();
        for (std::uint32_t f = 0; f < d.frames_in_flight() + 2; ++f) {
            d.begin_frame();
            (void)d.submit(r::QueueType::Graphics, {});
            d.end_frame();
        }
        d.wait_idle();
        const std::uint64_t layer = r::validation_count_in_process().messages - messages;
        std::printf("    %s: %llu bytes pending at the destroys; gpu errors %llu, validation messages %llu, errors %llu\n", backend_of(d).c_str(), static_cast<unsigned long long>(pending.pending_bytes),
                    static_cast<unsigned long long>(d.gpu_errors()), static_cast<unsigned long long>(layer), static_cast<unsigned long long>(errors.errors()));
        JAGE_CHECK(tex.valid() && buf.valid() && !d.alive(tex) && !d.alive(buf));
        JAGE_CHECK(pending.pending_bytes >= bytes.size());
        JAGE_CHECK(d.gpu_errors() == 0 && layer == 0 && errors.errors() == 0);
    }
}

// Metal: a submit that finds the gate closed (an app that ends in the background) drops the pending batch once, with one error, and a
// create with data after it returns no texture and adds nothing.
JAGE_TEST(reference, a_closed_gate_drops_the_pending_batch) {
#if defined(__APPLE__)
    r::DeviceDesc dd;
    dd.backend = r::Backend::Metal;
    dd.prefer_native = false;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "Metal upload fault tests");
    if (dev == nullptr) return;
    r::Device& d = *dev;
    const std::vector<std::uint8_t> bytes = upload_bytes(64 * 64 * 4, 7);
    r::TextureDesc td;
    td.width = td.height = 64;
    td.name = "upload-refused";
    const r::TextureHandle tex = d.create_texture(td, bytes);
    const r::UploadStats pending = d.upload_stats();
    g_upload_log.clear();
    jage::core::set_diagnostic_sink(&collect_upload_errors, nullptr);
    r::metal_faults::refuse_submits(1);
    (void)d.submit(r::QueueType::Graphics, {});
    r::metal_faults::refuse_submits(0);
    const r::TextureHandle after = d.create_texture(td, bytes);
    (void)d.submit(r::QueueType::Graphics, {});
    d.wait_idle();
    jage::test::install_sink();
    const r::UploadStats stats = d.upload_stats();
    std::printf("    %llu bytes pending before the refused submit, %llu dropped, %llu pending after; a create after it %s\n", static_cast<unsigned long long>(pending.pending_bytes),
                static_cast<unsigned long long>(stats.dropped_bytes), static_cast<unsigned long long>(stats.pending_bytes), after.valid() ? "made a texture" : "made nothing");
    JAGE_CHECK(tex.valid() && !after.valid());
    JAGE_CHECK(pending.pending_bytes == bytes.size() && stats.dropped_bytes == bytes.size() && stats.pending_bytes == 0 && stats.in_flight_bytes == 0);
    JAGE_CHECK(count_in(g_upload_log, "dropped") == 1);
    d.destroy(tex);
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// Metal: a batch whose command buffer fails on the GPU never signals its value; the device raises it at the completion, so the graphics
// submit that waits for the batch completes, the loss is reported once and counted as dropped, and a create after it uploads again.
JAGE_TEST(reference, a_failed_batch_holds_no_queue) {
#if defined(__APPLE__)
    r::DeviceDesc dd;
    dd.backend = r::Backend::Metal;
    dd.prefer_native = false;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "Metal upload fault tests");
    if (dev == nullptr) return;
    r::Device& d = *dev;
    const std::vector<std::uint8_t> bytes = upload_bytes(64 * 64 * 4, 11), later = upload_bytes(64 * 64 * 4, 12);
    r::TextureDesc td;
    td.width = td.height = 64;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource;
    td.name = "upload-failed";
    g_upload_log.clear();
    jage::core::set_diagnostic_sink(&collect_upload_errors, nullptr);
    r::metal_faults::fail_batches(1);
    const r::TextureHandle lost = d.create_texture(td, bytes);
    const std::uint64_t value = d.submit(r::QueueType::Graphics, {});
    r::metal_faults::fail_batches(0);
    const auto start = std::chrono::steady_clock::now();
    while (d.completed_value(r::QueueType::Graphics) < value && std::chrono::steady_clock::now() - start < std::chrono::seconds(5)) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const bool went_on = d.completed_value(r::QueueType::Graphics) >= value;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    const r::TextureHandle after = went_on ? d.create_texture(td, later) : r::TextureHandle{};
    const bool uploads_again = after.valid() && read_texture(d, after, 64, 64, r::ResourceState::CopyDest) == later;
    if (went_on) d.wait_idle();
    jage::test::install_sink();
    const r::UploadStats stats = d.upload_stats();
    std::printf("    the submit behind the failed batch completed %s after %.1f ms; %llu bytes dropped, %llu in flight; a create after it %s; %zu reports\n", went_on ? "yes" : "no", ms,
                static_cast<unsigned long long>(stats.dropped_bytes), static_cast<unsigned long long>(stats.in_flight_bytes), uploads_again ? "uploads its bytes" : "does not upload",
                count_in(g_upload_log, "failed on the GPU"));
    JAGE_CHECK(went_on && lost.valid() && uploads_again);
    JAGE_CHECK(stats.dropped_bytes == bytes.size() && stats.in_flight_bytes == 0 && count_in(g_upload_log, "failed on the GPU") == 1);
    d.destroy(lost);
    if (after.valid()) d.destroy(after);
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// Metal: a submit the gate refuses encodes no wait, so the batch committed before it is still waited for by the next submit that runs.
JAGE_TEST(reference, a_refused_submit_leaves_the_batch_to_the_next_submit) {
#if defined(__APPLE__)
    r::DeviceDesc dd;
    dd.backend = r::Backend::Metal;
    dd.prefer_native = false;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "Metal upload fault tests");
    if (dev == nullptr) return;
    r::Device& d = *dev;
    const std::vector<std::uint8_t> bytes = upload_bytes(32 * 32 * 4, 13);
    r::TextureDesc td;
    td.width = td.height = 32;
    td.name = "upload-before-refused";
    d.begin_frame();
    const r::TextureHandle tex = d.create_texture(td, bytes);
    d.end_frame();  // commits the batch
    const std::uint64_t before = r::metal_faults::batch_waits();
    r::metal_faults::refuse_submits(1);
    (void)d.submit(r::QueueType::Graphics, {});
    r::metal_faults::refuse_submits(0);
    const std::uint64_t at_refused = r::metal_faults::batch_waits() - before;
    (void)d.submit(r::QueueType::Graphics, {});
    const std::uint64_t at_next = r::metal_faults::batch_waits() - before;
    (void)d.submit(r::QueueType::Graphics, {});
    const std::uint64_t at_third = r::metal_faults::batch_waits() - before;
    d.wait_idle();
    std::printf("    batch waits encoded: %llu at the refused submit, %llu after the next, %llu after the one after it\n", static_cast<unsigned long long>(at_refused),
                static_cast<unsigned long long>(at_next), static_cast<unsigned long long>(at_third));
    JAGE_CHECK(tex.valid() && at_refused == 0 && at_next == 1 && at_third == 1);
    d.destroy(tex);
#else
    std::printf("    Metal only: skipped\n");
#endif
}

// the software adapter on request, by the description and by the environment, on a machine with a GPU as on one without
JAGE_TEST(reference, the_software_adapter_switch_gives_a_warp_device) {
#if defined(_WIN32)
    constexpr std::uint32_t kSoftwareFlag = 2;  // DXGI_ADAPTER_FLAG_SOFTWARE
    JAGE_CHECK(r::d3d12_software_adapter(kSoftwareFlag, 0x1414u, 0x8Cu) && r::d3d12_software_adapter(0, 0x1414u, 0x8Cu) && r::d3d12_software_adapter(kSoftwareFlag, 0, 0));
    JAGE_CHECK(!r::d3d12_software_adapter(0, 0x1002u, 0x15E7u) && !r::d3d12_software_adapter(0, 0x1414u, 0x8Du));
    r::DeviceDesc dd;
    dd.backend = r::Backend::D3D12;
    dd.prefer_native = false;
    std::unique_ptr<r::Device> plain = jage::test::create_native_device(dd, "D3D12 software adapter tests");
    if (plain == nullptr) return;
    // a machine whose only adapter is the Basic Render Driver (the CI guest) gets a software device without asking
    std::printf("    default device: %s%s\n", plain->capabilities().device_name.c_str(), plain->capabilities().software ? " (software)" : "");
    JAGE_CHECK(plain->capabilities().device_name.find("Basic Render Driver") == std::string::npos || plain->capabilities().software);
    plain.reset();
    dd.software_adapter = true;
    std::unique_ptr<r::Device> by_desc = jage::test::create_native_device(dd, "D3D12 software adapter tests");
    if (by_desc == nullptr) return;
    const std::string asked = by_desc->capabilities().device_name;
    const bool asked_software = by_desc->capabilities().software;
    by_desc.reset();
    dd.software_adapter = false;
    std::string caller;
    const bool caller_set = jage::platform::get_env("JAGE_D3D12_SOFTWARE", caller);
    JAGE_CHECK(jage::platform::set_env("JAGE_D3D12_SOFTWARE", "1"));
    std::unique_ptr<r::Device> by_env = jage::test::create_native_device(dd, "D3D12 software adapter tests");
    JAGE_CHECK(caller_set ? jage::platform::set_env("JAGE_D3D12_SOFTWARE", caller) : jage::platform::unset_env("JAGE_D3D12_SOFTWARE"));
    JAGE_CHECK(by_env != nullptr);
    if (by_env == nullptr) return;
    std::printf("    software adapter: %s by the description, %s by JAGE_D3D12_SOFTWARE\n", asked.c_str(), by_env->capabilities().device_name.c_str());
    JAGE_CHECK(asked_software && by_env->capabilities().software);
    JAGE_CHECK(asked.find("Basic Render Driver") != std::string::npos && by_env->capabilities().device_name.find("Basic Render Driver") != std::string::npos);
#else
    std::printf("    not D3D12: skipped\n");
#endif
}

// D3D12: after a hardware device removal, creating another device either warns on WARP fallback or is refused under JAGE_D3D12_NO_SOFTWARE_FALLBACK / allow_software = false.
JAGE_TEST(reference, a_d3d12_device_after_removal_warns_on_warp_fallback_and_refuses_under_the_switch) {
#if defined(_WIN32)
    struct EnvGuard {
        const char* name;
        std::string prev;
        bool had = false;
        explicit EnvGuard(const char* n) : name(n), had(jage::platform::get_env(n, prev)) {}
        ~EnvGuard() { (void)(had ? jage::platform::set_env(name, prev) : jage::platform::unset_env(name)); }
    };
    const EnvGuard keep_remove("JAGE_D3D12_REMOVE_AT_SUBMIT");
    const EnvGuard keep_no_fb("JAGE_D3D12_NO_SOFTWARE_FALLBACK");
    const EnvGuard keep_sw("JAGE_D3D12_SOFTWARE");
    (void)jage::platform::unset_env("JAGE_D3D12_SOFTWARE");
    (void)jage::platform::unset_env("JAGE_D3D12_NO_SOFTWARE_FALLBACK");

    r::DeviceDesc dd;
    dd.backend = r::Backend::D3D12;
    dd.prefer_native = false;
    JAGE_CHECK(jage::platform::set_env("JAGE_D3D12_REMOVE_AT_SUBMIT", "1"));
    std::unique_ptr<r::Device> first = jage::test::create_native_device(dd, "D3D12 removal fallback test");
    (void)jage::platform::unset_env("JAGE_D3D12_REMOVE_AT_SUBMIT");
    if (first == nullptr) { r::d3d12_faults::remove_at_submit(0); return; }
    const bool hardware = !first->capabilities().software;
    const std::string hw_name = first->capabilities().device_name;
    (void)first->submit(r::QueueType::Graphics, {});
    first->wait_idle();
    r::d3d12_faults::remove_at_submit(0);
    JAGE_CHECK(first->lost_reason().find("DXGI_ERROR_") != std::string::npos);

    const auto capture = [](const jage::core::Diagnostic& d, void* user) {
        if (d.severity == jage::core::Severity::Warning && d.subsystem == "rhi")
            static_cast<std::vector<std::string>*>(user)->emplace_back(d.message);
    };

    if (!hardware) {
        // CI guest without a hardware adapter: refusal switch refuses fallback while explicit software_adapter still succeeds.
        JAGE_CHECK(jage::platform::set_env("JAGE_D3D12_NO_SOFTWARE_FALLBACK", "1"));
        std::vector<std::string> warnings;
        jage::core::set_diagnostic_sink(capture, &warnings);
        std::unique_ptr<r::Device> refused = r::create_device(dd);
        jage::test::install_sink();
        JAGE_CHECK(refused == nullptr && !warnings.empty());
        first.reset();
        r::DeviceDesc sw_dd = dd;
        sw_dd.software_adapter = true;
        std::unique_ptr<r::Device> explicit_sw = r::create_device(sw_dd);
        JAGE_CHECK(explicit_sw != nullptr && explicit_sw->capabilities().software);
        std::printf("    no hardware adapter (%s): refusal switch returned null, explicit software_adapter succeeded\n", hw_name.c_str());
        return;
    }

    // Hardware adapter exists while `first` still holds the removed device: a new default device falls back to WARP and emits one rhi warning naming adapter and HRESULT.
    std::vector<std::string> warnings;
    jage::core::set_diagnostic_sink(capture, &warnings);
    std::unique_ptr<r::Device> fallback = r::create_device(dd);
    jage::test::install_sink();
    std::printf("    after removal of %s: fallback=%s (%s), %zu warning(s)%s%s\n", hw_name.c_str(),
                fallback != nullptr ? fallback->capabilities().device_name.c_str() : "null",
                fallback != nullptr && fallback->capabilities().software ? "software" : "hardware",
                warnings.size(), warnings.empty() ? "" : ": ", warnings.empty() ? "" : warnings.front().c_str());
    const auto has_hw_hr = [&](const std::vector<std::string>& ws) {
        for (const std::string& w : ws)
            if (w.find(hw_name) != std::string::npos && (w.find("DXGI_ERROR_") != std::string::npos || w.find("0x") != std::string::npos)) return true;
        return false;
    };
    JAGE_CHECK(fallback != nullptr && fallback->capabilities().software);
    JAGE_CHECK(warnings.size() == 1 && has_hw_hr(warnings) && warnings[0].find("WARP") != std::string::npos);
    fallback.reset();

    // Under JAGE_D3D12_NO_SOFTWARE_FALLBACK=1, try_create_native_device refuses WARP and returns null.
    warnings.clear();
    JAGE_CHECK(jage::platform::set_env("JAGE_D3D12_NO_SOFTWARE_FALLBACK", "1"));
    jage::core::set_diagnostic_sink(capture, &warnings);
    std::unique_ptr<r::Device> by_env;
    {
        const jage::test::StartRefusalExpected expected;
        by_env = jage::test::try_create_native_device("after-removal-no-fallback", false);
    }
    jage::test::install_sink();
    JAGE_CHECK(by_env == nullptr && has_hw_hr(warnings));

    // Explicit software_adapter still succeeds without a hardware-failure warning while JAGE_D3D12_NO_SOFTWARE_FALLBACK=1 is set.
    warnings.clear();
    r::DeviceDesc sw_dd = dd;
    sw_dd.software_adapter = true;
    jage::core::set_diagnostic_sink(capture, &warnings);
    std::unique_ptr<r::Device> explicit_sw = r::create_device(sw_dd);
    jage::test::install_sink();
    JAGE_CHECK(explicit_sw != nullptr && explicit_sw->capabilities().software && warnings.empty());
    explicit_sw.reset();

    // With the env switch unset, DeviceDesc::allow_software = false also refuses WARP fallback and warns.
    (void)jage::platform::unset_env("JAGE_D3D12_NO_SOFTWARE_FALLBACK");
    r::DeviceDesc hw_dd = dd;
    hw_dd.allow_software = false;
    warnings.clear();
    jage::core::set_diagnostic_sink(capture, &warnings);
    std::unique_ptr<r::Device> by_desc = r::create_device(hw_dd);
    jage::test::install_sink();
    JAGE_CHECK(by_desc == nullptr && has_hw_hr(warnings));
#else
    std::printf("    D3D12 only: skipped\n");
#endif
}

// D3D12: a debug-layer message stored after the last submit is counted by wait_idle, and by the device's end when no wait follows.
JAGE_TEST(reference, a_layer_message_after_the_last_submit_is_counted) {
#if defined(_WIN32)
    r::DeviceDesc dd;
    dd.backend = r::Backend::D3D12;
    dd.prefer_native = false;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "D3D12 layer message tests");
    if (dev == nullptr) return;
    if (r::validation_count_in_process().devices == 0) { std::printf("    no D3D12 debug layer: skipped\n"); return; }
    const jage::test::ValidationMessagesExpected expected;  // the stored message is the point of the test
    r::BufferDesc bd;
    bd.size = 256;
    bd.usage = r::BufferUsage::Storage;
    bd.name = "layer-message";
    (void)dev->submit(r::QueueType::Graphics, {});
    const std::uint64_t before = r::validation_count_in_process().messages;
    r::d3d12_faults::warn_at_next_destroy();
    dev->destroy(dev->create_buffer(bd));
    dev->wait_idle();
    const std::uint64_t at_wait = r::validation_count_in_process().messages - before;
    r::d3d12_faults::warn_at_next_destroy();
    dev->destroy(dev->create_buffer(bd));
    dev.reset();
    const std::uint64_t at_end = r::validation_count_in_process().messages - before - at_wait;
    std::printf("    a message after the last submit: %llu counted by wait_idle, %llu by the device's end\n", static_cast<unsigned long long>(at_wait), static_cast<unsigned long long>(at_end));
    JAGE_CHECK(at_wait == 1 && at_end == 1);
#else
    std::printf("    D3D12 only: skipped\n");
#endif
}

// D3D12: a device removed at the submit that would carry the pending batch drops the batch once, reports the removal once, and creates
// with data after it return nothing and add nothing.
JAGE_TEST(reference, a_lost_device_drops_its_pending_batch) {
#if defined(_WIN32)
    r::DeviceDesc dd;
    dd.backend = r::Backend::D3D12;
    dd.prefer_native = false;
    dd.validation = true;
    std::unique_ptr<r::Device> dev = jage::test::create_native_device(dd, "D3D12 upload fault tests");
    if (dev == nullptr) return;
    r::Device& d = *dev;
    const std::vector<std::uint8_t> bytes = upload_bytes(64 * 64 * 4, 8);
    r::TextureDesc td;
    td.width = td.height = 64;
    td.name = "upload-removed";
    r::BufferDesc bd;
    bd.size = bytes.size();
    bd.usage = r::BufferUsage::Storage;
    bd.name = "upload-removed";
    const r::TextureHandle tex = d.create_texture(td, bytes);
    const r::BufferHandle buf = d.create_buffer(bd, bytes);
    const r::UploadStats pending = d.upload_stats();
    g_upload_log.clear();
    jage::core::set_diagnostic_sink(&collect_upload_errors, nullptr);
    r::d3d12_faults::remove_at_submit(1);
    (void)d.submit(r::QueueType::Graphics, {});
    r::d3d12_faults::remove_at_submit(0);
    const r::TextureHandle after = d.create_texture(td, bytes);
    const r::BufferHandle after_buffer = d.create_buffer(bd, bytes);
    (void)d.submit(r::QueueType::Graphics, {});
    d.wait_idle();
    jage::test::install_sink();
    const r::UploadStats stats = d.upload_stats();
    std::printf("    %llu bytes pending before the removal, %llu dropped, %llu pending after; creates after it %s\n", static_cast<unsigned long long>(pending.pending_bytes),
                static_cast<unsigned long long>(stats.dropped_bytes), static_cast<unsigned long long>(stats.pending_bytes), after.valid() || after_buffer.valid() ? "made something" : "made nothing");
    JAGE_CHECK(tex.valid() && buf.valid() && !after.valid() && !after_buffer.valid());
    JAGE_CHECK(pending.pending_bytes == 2 * bytes.size() && stats.dropped_bytes == 2 * bytes.size() && stats.pending_bytes == 0 && stats.in_flight_bytes == 0);
    JAGE_CHECK(count_in(g_upload_log, "dropped") == 1 && count_in(g_upload_log, "device removed, found by") == 1);
#else
    std::printf("    D3D12 only: skipped\n");
#endif
}

// A thread reads the device's reports (memory by name, upload counters, frame stats, the Vulkan device report) while the frame's thread runs frames
// whose creates with data are reclaimed: neither waits on the other's locks; no progress for 120 s fails the run as a deadlock instead of hanging.
JAGE_TEST(reference, a_report_beside_frames_with_uploads_takes_its_locks_in_one_order) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        constexpr int kFrames = 600;
        constexpr int kReportsBefore = 64;
        constexpr int kReportsPerFrame = 1024;
        constexpr std::uint32_t kSize = 32;
        const auto publish = [](std::atomic<int>& a, int v) { a.store(v, std::memory_order_release); a.notify_all(); };
        const auto wait_until = [](const std::atomic<int>& a, int v) {
            for (int seen = a.load(std::memory_order_acquire); seen < v; seen = a.load(std::memory_order_acquire)) a.wait(seen, std::memory_order_acquire);
        };
        const auto run = [&]() -> double {
            std::atomic<int> started{0}, reporting{0}, working{0}, begun{0}, ended{0}, reported{0}, frames_done{0};
            std::atomic<std::uint64_t> reports{0}, inside{0}, rounds_with_inside{0}, rounds_in_begin{0}, capped{0};
            const std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
            std::thread reporter([&] {
                const auto report_once = [&] {
                    (void)d.memory_by_name();
                    (void)d.upload_stats();
                    (void)d.frame_stats();
#if defined(JAGE_RHI_VULKAN)
                    r::VulkanDeviceReport report;
                    (void)r::vulkan_device_report(d, report);
#endif
                    std::this_thread::yield();
                };
                for (int f = 1; f <= kFrames; ++f) {
                    wait_until(started, f);
                    publish(reporting, f);
                    int before = 0, n = 0;
                    std::uint64_t in_round = 0;
                    bool in_begin = false;
                    while (working.load(std::memory_order_acquire) < f && before < kReportsBefore) {
                        report_once();
                        ++before;
                    }
                    wait_until(working, f);
                    do {
                        const bool begin_open = begun.load(std::memory_order_acquire) < f;
                        report_once();
                        if (ended.load(std::memory_order_acquire) < f) ++in_round;
                        in_begin = in_begin || begin_open;
                        ++n;
                    } while (ended.load(std::memory_order_acquire) < f && n < kReportsPerFrame);
                    if (n == kReportsPerFrame && ended.load(std::memory_order_acquire) < f) capped.fetch_add(1, std::memory_order_relaxed);
                    if (in_round > 0) rounds_with_inside.fetch_add(1, std::memory_order_relaxed);
                    if (in_begin) rounds_in_begin.fetch_add(1, std::memory_order_relaxed);
                    inside.fetch_add(in_round, std::memory_order_relaxed);
                    reports.fetch_add(static_cast<std::uint64_t>(before + n), std::memory_order_relaxed);
                    publish(reported, f);
                }
            });
            std::thread framer([&] {
                const std::vector<std::uint8_t> bytes = upload_bytes(std::size_t{kSize} * kSize * 4, 3);
                r::CommandList* list = d.create_command_list(r::QueueType::Graphics, "report-frame");
                std::vector<r::TextureHandle> made;
                std::vector<r::BufferHandle> buffers;
                for (int f = 1; f <= kFrames; ++f) {
                    publish(started, f);
                    wait_until(reporting, f);
                    publish(working, f);
                    d.begin_frame();  // the batch reclaim and the deferred releases run here, beside the round's reports
                    publish(begun, f);
                    for (const r::TextureHandle t : made) d.destroy(t);
                    for (const r::BufferHandle b : buffers) d.destroy(b);
                    made.clear();
                    buffers.clear();
                    for (int k = 0; k < 4; ++k) {
                        r::TextureDesc td;
                        td.width = td.height = kSize;
                        td.usage = r::TextureUsage::Sampled;
                        td.name = "report-upload";
                        made.push_back(d.create_texture(td, bytes));
                        r::BufferDesc bd;
                        bd.size = bytes.size();
                        bd.usage = r::BufferUsage::Storage;
                        bd.name = "report-upload";
                        buffers.push_back(d.create_buffer(bd, bytes));
                    }
                    list->begin();
                    list->end();
                    r::CommandList* const lists[] = {list};
                    (void)d.submit(r::QueueType::Graphics, lists);
                    d.end_frame();
                    publish(ended, f);
                    wait_until(reported, f);
                }
                d.wait_idle();
                for (const r::TextureHandle t : made) d.destroy(t);
                for (const r::BufferHandle b : buffers) d.destroy(b);
                d.destroy_command_list(list);
                publish(frames_done, 1);
            });
            const auto progress = [&] {
                return started.load(std::memory_order_acquire) + ended.load(std::memory_order_acquire) + reported.load(std::memory_order_acquire) +
                       frames_done.load(std::memory_order_acquire);
            };
            int last = -1;
            auto last_change = std::chrono::steady_clock::now();
            while (frames_done.load(std::memory_order_acquire) == 0 || reported.load(std::memory_order_acquire) < kFrames) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                const auto now = std::chrono::steady_clock::now();
                if (const int now_progress = progress(); now_progress != last) {
                    last = now_progress;
                    last_change = now;
                } else if (now - last_change > std::chrono::seconds(120)) {
                    std::printf("    FAIL %s: no progress for 120 s (frames started %d, working %d, begun %d, ended %d of %d, report rounds done %d, frames done %d): a lock-order deadlock\n",
                                backend_of(d).c_str(), started.load(), working.load(), begun.load(), ended.load(), kFrames, reported.load(), frames_done.load());
                    std::fflush(stdout);
                    std::_Exit(1);
                }
            }
            framer.join();
            reporter.join();
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            std::printf("    %s: %d frames of 4 textures and 4 Device buffers with data each, %llu reports, %llu inside a frame's work in %llu rounds, "
                        "%llu rounds with a report started during begin_frame, %llu rounds ended by the cap of %d, %.0f ms, gpu errors %llu\n",
                        backend_of(d).c_str(), kFrames, static_cast<unsigned long long>(reports.load()), static_cast<unsigned long long>(inside.load()),
                        static_cast<unsigned long long>(rounds_with_inside.load()), static_cast<unsigned long long>(rounds_in_begin.load()),
                        static_cast<unsigned long long>(capped.load()), kReportsPerFrame, ms, static_cast<unsigned long long>(d.gpu_errors()));
            JAGE_CHECK(d.gpu_errors() == 0);
            return static_cast<double>(rounds_in_begin.load());
        };
        jage::test::timing_bound("rhi.reference rounds with a report during begin_frame", jage::test::Bound::AtLeast, kFrames / 10, "rounds of 600", run);
    }
}

// A texture that asks ShaderRead of its batch is in that state when the batch ran: the first barrier of a later list names ShaderRead as
// its state before (Vulkan's layout, D3D12's resource state), and the validation and debug layers stay silent.
JAGE_TEST(reference, a_texture_asked_shader_read_is_sampled_without_a_barrier) {
    for (std::unique_ptr<r::Device>& dev : upload_devices()) {
        r::Device& d = *dev;
        jage::core::ThreadErrorScope errors;
        const std::uint64_t messages = r::validation_count_in_process().messages;
        const std::vector<std::uint8_t> bytes = upload_bytes(32 * 32 * 4, 9);
        r::TextureDesc td;
        td.width = td.height = 32;
        td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
        td.upload_state = r::ResourceState::ShaderRead;
        td.name = "upload-shader-read";
        r::TextureDesc wrong = td;
        wrong.upload_state = r::ResourceState::RenderTarget;
        d.begin_frame();
        const r::TextureHandle tex = d.create_texture(td, bytes);
        const r::TextureHandle refused = d.create_texture(wrong, bytes);
        const std::vector<std::uint8_t> got = read_texture(d, tex, 32, 32, r::ResourceState::ShaderRead);
        d.end_frame();
        d.wait_idle();
        const std::uint64_t layer = r::validation_count_in_process().messages - messages;
        std::printf("    %s: read from ShaderRead %s; an upload state of RenderTarget %s; validation messages %llu\n", backend_of(d).c_str(), got == bytes ? "equal" : "different",
                    refused.valid() ? "made a texture" : "refused", static_cast<unsigned long long>(layer));
        JAGE_CHECK(tex.valid() && got == bytes && !refused.valid());
        JAGE_CHECK(d.gpu_errors() == 0 && layer == 0);
        d.destroy(tex);
    }
}

namespace {

// Eight render targets whose memory held 0.5 (the last left a RenderTarget) and one destroyed before any submit, cleared at creation:
// one batch of nine clears ahead of the next submit, every byte read back zero, a sampled-only texture refused, no layer message.
void clears_at_creation_share_one_batch(r::Device& d) {
    constexpr std::uint32_t kTargets = 8, kSize = 16;
    jage::core::ThreadErrorScope errors;
    const std::uint64_t messages = r::validation_count_in_process().messages;
    r::TextureDesc td;
    td.width = td.height = kSize;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
    td.name = "clear-at-creation";
    r::TextureDesc sampled = td;
    sampled.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless;
    d.begin_frame();
    std::vector<r::TextureHandle> made;
    for (std::uint32_t i = 0; i <= kTargets; ++i) made.push_back(d.create_texture(td));
    r::CommandList* fill = d.create_command_list(r::QueueType::Graphics, "clear-at-creation-fill");
    fill->begin();
    for (const r::TextureHandle t : made) {
        const r::TextureBarrier to_rt[] = {{t, r::ResourceState::Common, r::ResourceState::RenderTarget}};
        fill->barrier(to_rt, {});
        r::RenderPassDesc rp;
        rp.name = "clear-at-creation-fill";
        rp.color_count = 1;
        rp.colors[0].texture = t;
        rp.colors[0].load = r::LoadOp::Clear;
        for (float& c : rp.colors[0].clear) c = 0.5f;
        fill->begin_render_pass(rp);
        fill->end_render_pass();
        const r::TextureBarrier back[] = {{t, r::ResourceState::RenderTarget, r::ResourceState::Common}};
        fill->barrier(back, {});
    }
    fill->end();
    r::CommandList* const fills[] = {fill};
    d.wait(r::QueueType::Graphics, d.submit(r::QueueType::Graphics, fills));
    d.destroy_command_list(fill);
    const r::UploadStats before = d.upload_stats();
    bool taken = true;
    for (std::size_t i = 0; i < made.size(); ++i) taken = d.clear_at_creation(made[i], i + 2 == made.size() ? r::ResourceState::RenderTarget : r::ResourceState::ShaderRead) && taken;
    d.destroy(made.back());
    made.pop_back();
    const r::TextureHandle plain = d.create_texture(sampled);
    const bool refused = !d.clear_at_creation(plain, r::ResourceState::ShaderRead);
    const std::uint64_t refusals = errors.errors();
    const r::UploadStats pending = d.upload_stats();
    std::vector<std::vector<std::uint8_t>> got;
    // Metal reads one on the copy queue first: there the batch's wait, not the queue order, puts the read after the clear
    const bool across = d.capabilities().backend == r::Backend::Metal;
    if (across) got.push_back(read_texture(d, made[0], kSize, kSize, r::ResourceState::ShaderRead, r::QueueType::Copy));
    for (std::size_t i = across ? 1 : 0; i < made.size(); ++i)
        got.push_back(read_texture(d, made[i], kSize, kSize, i + 1 == made.size() ? r::ResourceState::RenderTarget : r::ResourceState::ShaderRead));
    const r::UploadStats after = d.upload_stats();
    d.end_frame();
    d.wait_idle();
    std::size_t zero = 0;
    for (const std::vector<std::uint8_t>& g : got) zero += std::all_of(g.begin(), g.end(), [](std::uint8_t b) { return b == 0; }) ? 1 : 0;
    const std::uint64_t layer = r::validation_count_in_process().messages - messages;
    std::printf("    %s: batches %llu at the clears, %llu after the reads, clears %llu; %zu of %u targets read zero%s; a sampled texture %s; validation messages %llu\n", backend_of(d).c_str(),
                static_cast<unsigned long long>(pending.batches - before.batches), static_cast<unsigned long long>(after.batches - before.batches),
                static_cast<unsigned long long>(after.clears_at_creation - before.clears_at_creation), zero, kTargets, across ? " (the first on the copy queue)" : "", refused ? "refused" : "taken", static_cast<unsigned long long>(layer));
    JAGE_CHECK(taken && refused && refusals == 1);
    JAGE_CHECK(pending.batches == before.batches && after.batches - before.batches == 1 && after.clears_at_creation - before.clears_at_creation == kTargets + 1);
    JAGE_CHECK(zero == kTargets);
    JAGE_CHECK(d.gpu_errors() == 0 && layer == 0);
    for (const r::TextureHandle t : made) d.destroy(t);
    d.destroy(plain);
}

}  // namespace

JAGE_TEST(reference, clears_at_creation_share_one_batch_and_read_back_zero) {
    for (std::unique_ptr<r::Device>& d : upload_devices())
        if (!not_on_gles(*d, kGlesNoBatch)) clears_at_creation_share_one_batch(*d);
}

namespace {

std::unique_ptr<r::Device> null_device() {
    r::DeviceDesc dd;
    dd.backend = r::Backend::Null;
    dd.prefer_native = false;
    return r::create_device(dd);
}

// One frame that records the uploads at the head of its list; the bytes recorded and what the device counted of them.
std::uint64_t upload_frame(r::Device& d, r::FrameUploads& uploads, r::CommandList* list, r::FrameUploads::Mode mode, std::uint64_t* counted = nullptr) {
    d.begin_frame();
    list->begin();
    const std::uint64_t bytes = uploads.record(*list, mode);
    list->end();
    r::CommandList* const lists[] = {list};
    (void)d.submit(r::QueueType::Graphics, lists);
    if (counted != nullptr) *counted = d.frame_stats().ui_upload_bytes;
    d.end_frame();
    return bytes;
}

r::TextureDesc rgba(std::uint32_t w, std::uint32_t h) {
    r::TextureDesc td;
    td.width = w;
    td.height = h;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::Bindless | r::TextureUsage::CopySource;
    td.name = "frame-upload";
    return td;
}

// Requests of several sizes under a bound of 64 KiB: each frame records at most the bound, tickets become ready in request order, and
// every texture holds its pixels.
void requests_keep_order_and_bound(r::Device& d) {
    constexpr std::uint64_t kBound = 64 << 10;
    r::FrameUploads uploads(d, kBound);
    const std::uint32_t sizes[][2] = {{64, 64}, {128, 128}, {200, 10}, {256, 256}, {32, 32}, {16, 300}};
    std::vector<r::FrameUploads::Ticket> tickets;
    std::vector<std::vector<std::uint8_t>> pixels;
    for (std::uint32_t i = 0; i < std::size(sizes); ++i) {
        pixels.push_back(upload_bytes(std::size_t{sizes[i][0]} * sizes[i][1] * 4, 20 + i));
        tickets.push_back(uploads.texture(rgba(sizes[i][0], sizes[i][1]), pixels.back()));
    }
    r::CommandList* list = d.create_command_list(r::QueueType::Graphics, "frame-uploads");
    std::uint64_t most = 0, frames = 0;
    bool in_order = true, counted_equal = true;
    while (uploads.pending() != 0 && frames < 100) {
        std::uint64_t counted = 0;
        const std::uint64_t bytes = upload_frame(d, uploads, list, r::FrameUploads::Mode::Bounded, &counted);
        most = std::max(most, bytes);
        counted_equal = counted_equal && counted == bytes;
        ++frames;
        bool seen_waiting = false;
        for (const r::FrameUploads::Ticket t : tickets) {
            if (!uploads.ready(t)) seen_waiting = true;
            else if (seen_waiting) in_order = false;
        }
    }
    std::size_t equal = 0;
    for (std::size_t i = 0; i < tickets.size(); ++i) {
        const r::TextureHandle t = uploads.take(tickets[i]);
        if (t.valid() && read_texture(d, t, sizes[i][0], sizes[i][1], r::ResourceState::ShaderRead) == pixels[i]) ++equal;
        if (t.valid()) d.destroy(t);
    }
    d.wait_idle();
    std::printf("    %s: %zu requests over %llu frames, at most %llu bytes a frame (bound %llu), ready in request order %s, counted by the device %s, %zu equal\n",
                backend_of(d).c_str(), tickets.size(), static_cast<unsigned long long>(frames), static_cast<unsigned long long>(most), static_cast<unsigned long long>(kBound),
                in_order ? "yes" : "no", counted_equal ? "yes" : "no", equal);
    JAGE_CHECK(uploads.pending() == 0 && most <= kBound && in_order && counted_equal && equal == tickets.size());
    d.destroy_command_list(list);
}

// A 2048 x 2048 RGBA8 image under 256 KiB a frame: 64 bands of 32 rows, the ticket ready after the last one only, the pixels whole.
void large_image_in_bands(r::Device& d) {
    constexpr std::uint64_t kBound = 256 << 10;
    constexpr std::uint32_t kSize = 2048;
    r::FrameUploads uploads(d, kBound);
    const std::vector<std::uint8_t> pixels = upload_bytes(std::size_t{kSize} * kSize * 4, 30);
    const r::FrameUploads::Ticket t = uploads.texture(rgba(kSize, kSize), pixels);
    r::CommandList* list = d.create_command_list(r::QueueType::Graphics, "frame-uploads");
    std::uint32_t frames = 0, ready_early = 0;
    std::uint64_t most = 0;
    while (uploads.pending() != 0 && frames < 200) {
        if (uploads.ready(t)) ++ready_early;
        most = std::max(most, upload_frame(d, uploads, list, r::FrameUploads::Mode::Bounded));
        ++frames;
        if (uploads.pending() != 0 && uploads.take(t).valid()) ++ready_early;
    }
    const r::TextureHandle tex = uploads.take(t);
    const bool equal = tex.valid() && read_texture(d, tex, kSize, kSize, r::ResourceState::ShaderRead) == pixels;
    d.wait_idle();
    const std::uint64_t ring_cap = (std::uint64_t{d.frames_in_flight()} + 1) * uploads.slot_bytes();
    std::printf("    %s: ready after %u frames of at most %llu bytes, ready before its last band %u times, pixels %s; staging: a ring of %llu bytes (at most %llu), %llu buffers of their own\n",
                backend_of(d).c_str(), frames, static_cast<unsigned long long>(most), ready_early, equal ? "equal" : "different", static_cast<unsigned long long>(uploads.ring_bytes()),
                static_cast<unsigned long long>(ring_cap), static_cast<unsigned long long>(uploads.own_buffers()));
    JAGE_CHECK(frames == 64 && most <= kBound && ready_early == 0 && equal && uploads.own_buffers() == 0 && uploads.ring_bytes() <= ring_cap);
    if (tex.valid()) d.destroy(tex);
    d.destroy_command_list(list);
}

// A loading frame records every request at once whatever the bound; a rectangle copy leaves the texture as it was until it is recorded.
void loading_frames_and_rectangles(r::Device& d) {
    r::FrameUploads uploads(d, 64 << 10);
    const std::vector<std::uint8_t> a = upload_bytes(512 * 512 * 4, 40), b = upload_bytes(512 * 512 * 4, 41);
    const r::FrameUploads::Ticket ta = uploads.texture(rgba(512, 512), a), tb = uploads.texture(rgba(512, 512), b);
    r::CommandList* list = d.create_command_list(r::QueueType::Graphics, "frame-uploads");
    const std::uint64_t loading = upload_frame(d, uploads, list, r::FrameUploads::Mode::Unbounded);
    const bool both = uploads.ready(ta) && uploads.ready(tb);
    const r::TextureHandle first = uploads.take(ta), second = uploads.take(tb);
    const std::vector<std::uint8_t> patch = upload_bytes(32 * 32 * 4, 42);
    const r::FrameUploads::Ticket tp = uploads.copy(first, r::TextureRegion{0, 0, 16, 16, 0, 32, 32, 1}, patch, r::ResourceState::ShaderRead, r::ResourceState::ShaderRead);
    const bool unchanged = read_texture(d, first, 512, 512, r::ResourceState::ShaderRead) == a;
    (void)upload_frame(d, uploads, list, r::FrameUploads::Mode::Bounded);
    std::vector<std::uint8_t> want = a;
    for (std::uint32_t y = 0; y < 32; ++y) std::memcpy(want.data() + (std::size_t{16 + y} * 512 + 16) * 4, patch.data() + std::size_t{y} * 32 * 4, 32 * 4);
    const bool patched = uploads.ready(tp) && read_texture(d, first, 512, 512, r::ResourceState::ShaderRead) == want;
    const bool other = read_texture(d, second, 512, 512, r::ResourceState::ShaderRead) == b;
    d.wait_idle();
    std::printf("    %s: a loading frame recorded %llu bytes (bound 65536), both ready %s; the rectangle: before its frame unchanged %s, after it %s; the other texture %s\n", backend_of(d).c_str(),
                static_cast<unsigned long long>(loading), both ? "yes" : "no", unchanged ? "yes" : "no", patched ? "written" : "wrong", other ? "equal" : "different");
    JAGE_CHECK(loading == 2ull * 512 * 2048 && both && unchanged && patched && other);
    d.destroy(first);
    d.destroy(second);
    d.destroy_command_list(list);
}

// A rectangle over the bound copied into a texture that every frame binds for sampling: each band's list leaves it shader readable, so the
// null device's state check passes at every bind between bands; the rest of the texture keeps its texels and the rectangle arrives whole.
void a_banded_rectangle_into_a_drawn_texture(r::Device& d) {
    constexpr std::uint32_t kSize = 64, kRows = 32;
    const std::uint32_t pitch = r::texture_copy_pitch(kSize * 4);
    r::FrameUploads uploads(d, std::uint64_t{pitch} * 8);
    const std::vector<std::uint8_t> old_texels = upload_bytes(std::size_t{kSize} * kSize * 4, 50), rows = upload_bytes(std::size_t{kSize} * kRows * 4, 51);
    r::TextureDesc td = rgba(kSize, kSize);
    td.usage = td.usage | r::TextureUsage::CopyDest;
    td.upload_state = r::ResourceState::ShaderRead;
    const r::TextureHandle page = d.create_texture(td, old_texels);
    r::TextureDesc cd;
    cd.width = cd.height = 8;
    cd.usage = r::TextureUsage::RenderTarget;
    cd.name = "banded-target";
    const r::TextureHandle target = d.create_texture(cd);
    const r::FrameUploads::Ticket t = uploads.copy(page, r::TextureRegion{0, 0, 0, 16, 0, kSize, kRows, 1}, rows, r::ResourceState::ShaderRead, r::ResourceState::ShaderRead);
    r::CommandList* list = d.create_command_list(r::QueueType::Graphics, "banded-draw");
    jage::core::ThreadErrorScope errors;
    std::uint32_t bands = 0, ready_early = 0;
    r::ResourceState target_state = r::ResourceState::Common;
    while (uploads.pending() != 0 && bands < 20) {
        d.begin_frame();
        list->begin();
        if (uploads.record(*list, r::FrameUploads::Mode::Bounded) != 0) ++bands;
        if (uploads.pending() != 0 && uploads.ready(t)) ++ready_early;
        const r::TextureBarrier to_rt[] = {{target, target_state, r::ResourceState::RenderTarget}};
        list->barrier(to_rt, {});
        target_state = r::ResourceState::RenderTarget;
        r::RenderPassDesc rp;
        rp.name = "banded-draw";
        rp.color_count = 1;
        rp.colors[0].texture = target;
        list->begin_render_pass(rp);
        list->set_parameter_texture(r::BindingKind::Texture, 0, page, r::TextureRange{});
        list->end_render_pass();
        list->end();
        r::CommandList* const lists[] = {list};
        (void)d.submit(r::QueueType::Graphics, lists);
        d.end_frame();
    }
    const std::uint64_t state_errors = errors.errors();
    std::vector<std::uint8_t> want = old_texels;
    std::memcpy(want.data() + std::size_t{16} * kSize * 4, rows.data(), rows.size());
    const bool whole = d.capabilities().backend == r::Backend::Null || read_texture(d, page, kSize, kSize, r::ResourceState::ShaderRead) == want;
    d.wait_idle();
    std::printf("    %s: the rectangle in %u bands, the page bound for sampling after each: %llu state errors, ready before its last band %u times, the page %s\n", backend_of(d).c_str(), bands,
                static_cast<unsigned long long>(state_errors), ready_early, whole ? "as written" : "different");
    JAGE_CHECK(bands == 4 && state_errors == 0 && ready_early == 0 && uploads.ready(t) && whole);
    d.destroy_command_list(list);
    d.destroy(page);
    d.destroy(target);
}

// A rectangle asked first behind a 2048 x 2048 image is ready after its own frame; without `first` it waits.
void a_first_copy_behind_an_image(r::Device& d) {
    constexpr std::uint64_t kBound = 256 << 10;
    constexpr std::uint32_t kSize = 2048, kPage = 64, kGlyphW = 30, kGlyphH = 40;
    const std::vector<std::uint8_t> pixels = upload_bytes(std::size_t{kSize} * kSize * 4, 60), glyph = upload_bytes(std::size_t{kGlyphW} * kGlyphH, 61);
    r::TextureDesc pd;
    pd.width = pd.height = kPage;
    pd.format = r::Format::R8Unorm;
    pd.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    pd.upload_state = r::ResourceState::ShaderRead;
    pd.name = "glyph-page";
    const std::vector<std::uint8_t> zeros(std::size_t{kPage} * kPage, 0);
    r::CommandList* list = d.create_command_list(r::QueueType::Graphics, "frame-uploads");
    std::uint32_t glyph_frames[2] = {0, 0}, image_frames[2] = {0, 0};
    bool glyph_equal = true, image_equal = true;
    for (int lane = 0; lane < 2; ++lane) {
        const r::TextureHandle page = d.create_texture(pd, zeros);
        r::FrameUploads uploads(d, kBound);
        const r::FrameUploads::Ticket image = uploads.texture(rgba(kSize, kSize), pixels);
        r::FrameUploads::Ticket rect = 0;
        std::uint32_t frames = 0, asked_at = 0;
        while ((uploads.pending() != 0 || rect == 0) && frames < 200) {
            if (frames == 3) { rect = uploads.copy(page, r::TextureRegion{0, 0, 5, 7, 0, kGlyphW, kGlyphH, 1}, glyph, r::ResourceState::ShaderRead, r::ResourceState::ShaderRead, lane == 0); asked_at = frames; }
            (void)upload_frame(d, uploads, list, r::FrameUploads::Mode::Bounded);
            ++frames;
            if (rect != 0 && glyph_frames[lane] == 0 && uploads.ready(rect)) glyph_frames[lane] = frames - asked_at;
            if (image_frames[lane] == 0 && uploads.ready(image)) image_frames[lane] = frames;
        }
        const r::TextureHandle tex = uploads.take(image);
        image_equal = image_equal && tex.valid() && read_texture(d, tex, kSize, kSize, r::ResourceState::ShaderRead) == pixels;
        if (d.capabilities().backend != r::Backend::Null) {
            std::vector<std::uint8_t> got = read_texture(d, page, kPage / 4, kPage, r::ResourceState::ShaderRead), want = zeros;  // R8 rows read as RGBA texels of four
            for (std::uint32_t y = 0; y < kGlyphH; ++y) std::memcpy(want.data() + std::size_t{7 + y} * kPage + 5, glyph.data() + std::size_t{y} * kGlyphW, kGlyphW);
            glyph_equal = glyph_equal && got == want;
        }
        d.wait_idle();
        if (tex.valid()) d.destroy(tex);
        d.destroy(page);
    }
    std::printf("    %s: a rectangle asked first behind a 2048 x 2048 image ready after %u frame(s), the image after %u frames; without first: %u frames, the image after %u; pixels %s\n",
                backend_of(d).c_str(), glyph_frames[0], image_frames[0], glyph_frames[1], image_frames[1], glyph_equal && image_equal ? "equal" : "different");
    // 16 MiB at 256 KiB a frame is 64 frames; the rectangle's rows take a part of one
    JAGE_CHECK(glyph_frames[0] == 1 && image_frames[0] >= 64 && image_frames[0] <= 65 && glyph_frames[1] > 50 && image_frames[1] == 64 && glyph_equal && image_equal);
    d.destroy_command_list(list);
}

// A non-4x4 compressed texture (ASTC 6x6, partial edge blocks) uploaded in bands through FrameUploads arrives byte for byte.
void a_banded_astc_texture_arrives_whole(r::Device& d) {
    if (!d.supports_format(r::Format::ASTC6x6Unorm, r::TextureUsage::Sampled)) return;
    constexpr std::uint32_t kW = 29, kH = 29;
    const std::uint32_t bw = r::format_block_width(r::Format::ASTC6x6Unorm), bh = r::format_block_height(r::Format::ASTC6x6Unorm);
    const std::uint32_t cols = (kW + bw - 1) / bw, rows = (kH + bh - 1) / bh;
    const std::uint32_t row_bytes = cols * r::format_bytes_per_block(r::Format::ASTC6x6Unorm);
    const std::uint32_t pitch = r::texture_copy_pitch(row_bytes);
    const std::vector<std::uint8_t> blocks = upload_bytes(std::size_t{rows} * row_bytes, 73);
    r::TextureDesc td;
    td.width = kW; td.height = kH;
    td.format = r::Format::ASTC6x6Unorm;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopyDest | r::TextureUsage::CopySource;
    td.upload_state = r::ResourceState::ShaderRead;
    td.name = "banded-astc-6x6";
    r::FrameUploads uploads(d, std::uint64_t{row_bytes} * 2);  // 2 block rows per band -> 3 bands for 5 block rows
    const r::FrameUploads::Ticket ticket = uploads.texture(td, blocks);
    JAGE_CHECK(ticket != 0);
    if (ticket == 0) return;
    r::CommandList* list = d.create_command_list(r::QueueType::Graphics, "banded-astc");
    std::uint32_t bands = 0;
    while (uploads.pending() != 0 && bands < 10) {
        if (upload_frame(d, uploads, list, r::FrameUploads::Mode::Bounded) != 0) ++bands;
    }
    const r::TextureHandle tex = uploads.take(ticket);
    JAGE_CHECK(bands == 3 && uploads.ready(ticket) && tex.valid());
    bool equal = false;
    if (tex.valid()) {
        r::BufferDesc rd;
        rd.size = std::uint64_t{pitch} * rows;
        rd.memory = r::MemoryKind::Readback;
        rd.usage = r::BufferUsage::CopyDest;
        rd.name = "astc-rb";
        const r::BufferHandle rb = d.create_buffer(rd);
        list->begin();
        const r::TextureBarrier to_src[] = {{tex, r::ResourceState::ShaderRead, r::ResourceState::CopySource}};
        list->barrier(to_src, {});
        list->copy_texture_to_buffer(tex, r::TextureRegion{}, rb, 0, pitch);
        list->end();
        r::CommandList* const lists[] = {list};
        d.wait(r::QueueType::Graphics, d.submit(r::QueueType::Graphics, lists));
        std::vector<std::uint8_t> got(blocks.size(), 0);
        if (const auto* p = static_cast<const std::uint8_t*>(d.map(rb)); p != nullptr) {
            for (std::uint32_t y = 0; y < rows; ++y) std::memcpy(got.data() + std::size_t{y} * row_bytes, p + std::size_t{y} * pitch, row_bytes);
            d.unmap(rb);
        }
        equal = got == blocks;
        d.destroy(rb);
        d.destroy(tex);
    }
    d.wait_idle();
    d.destroy_command_list(list);
    std::printf("    %s: astc-6x6 %ux%u (%u block rows) in %u bands, blocks %s\n", backend_of(d).c_str(), kW, kH, rows, bands, equal ? "equal" : "different");
    JAGE_CHECK(equal);
}

}  // namespace

JAGE_TEST(null, a_frame_upload_keeps_its_bands_during_a_pause) {
    auto inner = null_device();
    if (!inner) return;
    const auto caps = inner->capabilities();
    r::testing::PausableDevice dev(std::move(inner), caps);
    r::FrameUploads uploads(dev, 1024);
    const auto pixels = upload_bytes(1024, 17);
    const auto ticket = uploads.texture(rgba(16, 16), pixels);
    auto* list = dev.create_command_list(r::QueueType::Graphics, "paused-upload");
    dev.pause(false);
    list->begin();
    JAGE_CHECK(uploads.record(*list, r::FrameUploads::Mode::Bounded) == 0 && !uploads.ready(ticket) && uploads.pending_bytes() == pixels.size());
    list->end();
    dev.resume();
    JAGE_CHECK(upload_frame(dev, uploads, list, r::FrameUploads::Mode::Bounded) == pixels.size());
    const auto texture = uploads.take(ticket);
    JAGE_CHECK(texture.valid() && read_texture(dev, texture, 16, 16, r::ResourceState::ShaderRead) == pixels);
    if (texture.valid()) dev.destroy(texture);
    dev.destroy_command_list(list);
}

JAGE_TEST(null, a_copy_asked_first_goes_ahead_of_an_image_in_bands) { if (auto d = null_device()) a_first_copy_behind_an_image(*d); }
JAGE_TEST(null, a_banded_astc_texture_arrives_whole) { if (auto d = null_device()) a_banded_astc_texture_arrives_whole(*d); }
JAGE_TEST(reference, a_banded_astc_texture_arrives_whole) {
    for (std::unique_ptr<r::Device>& d : upload_devices())
        if (!not_on_gles(*d, "OpenGL ES reads no compressed blocks back")) a_banded_astc_texture_arrives_whole(*d);
}
JAGE_TEST(reference, a_copy_asked_first_goes_ahead_of_an_image_in_bands) { for (std::unique_ptr<r::Device>& d : upload_devices()) a_first_copy_behind_an_image(*d); }
JAGE_TEST(null, clears_at_creation_share_one_batch_and_read_back_zero) { if (auto d = null_device()) clears_at_creation_share_one_batch(*d); }
JAGE_TEST(null, frame_uploads_keep_request_order_and_the_bound) { if (auto d = null_device()) requests_keep_order_and_bound(*d); }
JAGE_TEST(null, frame_uploads_a_large_image_arrives_in_bands) { if (auto d = null_device()) large_image_in_bands(*d); }
JAGE_TEST(null, loading_frames_record_without_the_bound) { if (auto d = null_device()) loading_frames_and_rectangles(*d); }
JAGE_TEST(null, a_banded_rectangle_leaves_its_drawn_texture_readable_after_every_band) { if (auto d = null_device()) a_banded_rectangle_into_a_drawn_texture(*d); }
JAGE_TEST(reference, frame_uploads_keep_request_order_and_the_bound) { for (std::unique_ptr<r::Device>& d : upload_devices()) requests_keep_order_and_bound(*d); }
JAGE_TEST(reference, frame_uploads_a_large_image_arrives_in_bands) { for (std::unique_ptr<r::Device>& d : upload_devices()) large_image_in_bands(*d); }
JAGE_TEST(reference, loading_frames_record_without_the_bound) { for (std::unique_ptr<r::Device>& d : upload_devices()) loading_frames_and_rectangles(*d); }

#if defined(JAGE_RHI_VULKAN)
namespace {
namespace platform = jage::platform;
constexpr auto kGraphics = r::QueueType::Graphics;
constexpr auto kCopy = r::QueueType::Copy;

r::VulkanDeviceReport report_of(const r::Device& d) {
    r::VulkanDeviceReport report;
    JAGE_CHECK(r::vulkan_device_report(d, report));
    return report;
}

std::unique_ptr<r::Device> transfer_device(std::string_view mode = {}) {
    if (jage::test::forced_gles_class() != r::DeviceClass::None) return {};
    std::string prior, sync;
    const bool had = platform::get_env("JAGE_VULKAN_TRANSFER", prior);
    const bool had_sync = platform::get_env("JAGE_VULKAN_SYNC_VALIDATION", sync);
    if (!mode.empty()) JAGE_CHECK(platform::set_env("JAGE_VULKAN_TRANSFER", mode));
    JAGE_CHECK(platform::set_env("JAGE_VULKAN_SYNC_VALIDATION", "1"));
    r::DeviceDesc desc;
    desc.prefer_native = false;
    desc.backend = r::Backend::Vulkan;
    desc.validation = true;
    auto d = r::create_device(desc);
    if (!mode.empty()) JAGE_CHECK(had ? platform::set_env("JAGE_VULKAN_TRANSFER", prior) : platform::unset_env("JAGE_VULKAN_TRANSFER"));
    JAGE_CHECK(had_sync ? platform::set_env("JAGE_VULKAN_SYNC_VALIDATION", sync) : platform::unset_env("JAGE_VULKAN_SYNC_VALIDATION"));
    if (!d) {
        JAGE_CHECK(!jage::test::vulkan_required());
        std::printf("    Vulkan unavailable, skipped\n");
    } else {
        const auto report = report_of(*d);
        JAGE_CHECK(report.sync_validation || (!report.validation_layer && !jage::test::vulkan_required()));
        std::printf("    %s graphics family %u, copy family %u, transfer path %d, sync validation %d\n",
                    d->capabilities().device_name.c_str(), report.graphics_family, d->capabilities().copy_queue_family, report.transfer, report.sync_validation);
    }
    return d;
}

std::uint64_t submit_list(r::Device& d, r::CommandList* list) {
    list->end();
    r::CommandList* const lists[] = {list};
    std::uint64_t value = 0;
    JAGE_CHECK(d.try_submit(list->queue(), lists, value) && value != 0);
    return value;
}

void image_handover(r::Device& d) {
    const auto report = report_of(d);
    const auto& caps = d.capabilities();
    JAGE_CHECK(caps.async_copy == (report.transfer ? caps.copy_queue_family != report.graphics_family : report.queues > 1));
    const auto bytes = upload_bytes(64 * 64 * 4, 33);
    r::BufferDesc bd;
    bd.memory = r::MemoryKind::Upload;
    bd.usage = r::BufferUsage::CopySource;
    bd.size = bytes.size();
    const auto upload = d.create_buffer(bd, bytes);
    r::TextureDesc td;
    td.width = td.height = 64;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource | r::TextureUsage::Sampled;
    const auto a = d.create_texture(td), b = d.create_texture(td), dead = d.create_texture(td);
    auto* list = d.create_command_list(kCopy, "whole-level");
    d.wait_idle();
    const auto before = report_of(d);
    const auto send = [&](r::TextureHandle t, r::TextureRegion part = {}) {
        list->begin();
        list->copy_buffer_to_texture(upload, 0, 256, t, part);
        return submit_list(d, list);
    };
    jage::core::mark_frame();
    const auto first = send(a), second = send(b), third = send(dead);
    d.wait(kCopy, third);
    JAGE_CHECK(d.submit_state(kCopy, first) == r::SubmitState::Done && first < second && second < third);
    d.destroy(dead);
    (void)d.submit(kGraphics, {});
    const auto unrelated = report_of(d);
    JAGE_CHECK(jage::core::latest_value("rhi.copy_queue_family", true) == caps.copy_queue_family);
    if (report.transfer) {
        JAGE_CHECK(unrelated.transfer_submits == before.transfer_submits + 3);
        JAGE_CHECK(unrelated.pending_ranges == 3 && unrelated.acquired_ranges == before.acquired_ranges);
    } else JAGE_CHECK(unrelated.graphics_copies == before.graphics_copies + 3 && unrelated.pending_ranges == 0);
    d.queue_wait(kGraphics, kCopy, first);
    JAGE_CHECK(read_texture(d, a, 64, 64, r::ResourceState::Common) == bytes);
    if (report.transfer) JAGE_CHECK(report_of(d).pending_ranges == 2);
    d.queue_wait(r::QueueType::Compute, kCopy, second);
    (void)d.submit(r::QueueType::Compute, {});
    d.wait_idle();
    if (report.transfer) JAGE_CHECK(report_of(d).pending_ranges == 1);
    d.queue_wait(kGraphics, kCopy, third);
    JAGE_CHECK(read_texture(d, b, 64, 64, r::ResourceState::Common) == bytes);
    JAGE_CHECK(report_of(d).pending_ranges == 0);
    const auto whole = send(a);
    const auto partial = report_of(d);
    r::TextureRegion part;
    part.width = 32;
    part.height = 32;
    const auto fourth = send(a, part);
    JAGE_CHECK(whole < fourth);
    JAGE_CHECK(report_of(d).pending_ranges == (report.transfer && !caps.copy_whole_mips ? 1u : 0u));
    d.queue_wait(kGraphics, kCopy, fourth);
    JAGE_CHECK(read_texture(d, a, 64, 64, r::ResourceState::Common) == bytes);
    JAGE_CHECK(report_of(d).graphics_copies == partial.graphics_copies + (report.transfer && !caps.copy_whole_mips ? 0u : 1u));
    td.format = r::Format::D32Float;
    td.usage = r::TextureUsage::CopyDest | r::TextureUsage::CopySource | r::TextureUsage::DepthStencil;
    const auto depth = d.create_texture(td);
    d.wait_idle();
    const auto prior_depth = report_of(d);
    std::memset(d.map(upload), 0, bytes.size());
    d.unmap(upload);
    const auto fifth = send(depth);
    d.queue_wait(kGraphics, kCopy, fifth);
    JAGE_CHECK(read_texture(d, depth, 64, 64, r::ResourceState::Common) == std::vector<std::uint8_t>(bytes.size()));
    JAGE_CHECK(jage::core::latest_value("rhi.copy_queue_family", true) == report.graphics_family);
    JAGE_CHECK(report_of(d).graphics_copies == prior_depth.graphics_copies + 1);
    d.destroy_command_list(list);
    d.destroy(upload);
    d.destroy(a);
    d.destroy(b);
    d.destroy(depth);
    const auto before_data = report_of(d);
    td.format = r::Format::RGBA8Unorm;
    td.usage = r::TextureUsage::CopySource | r::TextureUsage::Sampled;
    const auto copy_dest = d.create_texture(td, bytes);
    td.upload_state = r::ResourceState::ShaderRead;
    const auto shader_read = d.create_texture(td, bytes);
    d.wait_idle();
    const auto after_data = report_of(d);
    JAGE_CHECK(after_data.transfer_submits == before_data.transfer_submits + (report.transfer ? 1u : 0u));
    JAGE_CHECK(after_data.acquired_ranges == before_data.acquired_ranges + (report.transfer ? 2u : 0u));
    JAGE_CHECK(d.upload_stats().in_flight_bytes == 0);
    JAGE_CHECK(read_texture(d, copy_dest, 64, 64, r::ResourceState::CopyDest) == bytes);
    JAGE_CHECK(read_texture(d, shader_read, 64, 64, r::ResourceState::ShaderRead) == bytes);
    d.destroy(copy_dest);
    d.destroy(shader_read);
    d.wait_idle();
    JAGE_CHECK(report_of(d).validation_messages == 0 && d.gpu_errors() == 0);
}
}  // namespace

JAGE_TEST(reference, vulkan_copy_wait_acquires_only_the_images_through_its_value) {
    const jage::core::ProfilerConsumer consumer;
    const auto messages = r::vulkan_validation_messages_in_process();
    if (auto d = transfer_device()) image_handover(*d);
    if (auto d = transfer_device("0")) {
        JAGE_CHECK(!report_of(*d).transfer && !d->capabilities().copy_whole_mips);
        image_handover(*d);
    }
    if (auto d = transfer_device("simulate")) {
        JAGE_CHECK(report_of(*d).transfer && d->capabilities().copy_whole_mips);
        image_handover(*d);
    }
    JAGE_CHECK(r::vulkan_validation_messages_in_process() == messages);
}

JAGE_TEST(reference, vulkan_failed_upload_does_not_refuse_the_frame) {
    auto dev = transfer_device();
    if (!dev) return;
    auto& d = *dev;
    const auto bytes = upload_bytes(256, 19);
    r::BufferDesc bd;
    bd.size = bytes.size();
    bd.memory = r::MemoryKind::Upload;
    bd.usage = r::BufferUsage::CopySource;
    const auto from = d.create_buffer(bd, bytes);
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    const auto to = d.create_buffer(bd);
    auto* list = d.create_command_list(kGraphics, "surviving-frame");
    list->begin();
    list->copy_buffer(from, 0, to, 0, bytes.size());
    list->end();
    d.wait_idle();
    const auto refused = d.refused_submits();
    r::TextureDesc td;
    td.width = td.height = 8;
    td.usage = r::TextureUsage::Sampled;
    jage::core::ThreadErrorScope errors;
    const auto bad = d.create_texture(td, bytes);
    r::vulkan_faults::fail_next_copy();
    r::CommandList* const lists[] = {list};
    std::uint64_t value = 0;
    JAGE_CHECK(d.try_submit(kGraphics, lists, value) && value != 0);
    d.wait(kGraphics, value);
    const auto* read = static_cast<const std::uint8_t*>(d.map(to));
    JAGE_CHECK(read && std::memcmp(read, bytes.data(), bytes.size()) == 0);
    d.unmap(to);
    JAGE_CHECK(d.refused_submits() == refused && d.gpu_errors() == 1 && errors.errors() == 1);
    const auto another = d.create_texture(td, bytes);
    r::vulkan_faults::fail_next_copy();
    JAGE_CHECK(!d.try_submit(kCopy, {}, value) && value == 0 && d.refused_submits() == refused + 1);
    JAGE_CHECK(errors.errors() == 2 && d.lost_reason().empty());
    d.destroy_command_list(list);
    d.destroy(bad);
    d.destroy(another);
    d.destroy(from);
    d.destroy(to);
    d.wait_idle();
}

JAGE_TEST(reference, vulkan_unreadable_counter_reports_a_reason_to_the_host) {
    auto d = transfer_device();
    if (!d) return;
    const auto value = d->submit(kCopy, {});
    d->wait(kCopy, value);
    jage::core::ThreadErrorScope errors;
    r::vulkan_faults::fail_copy_counter();
    JAGE_CHECK(d->submit_state(kCopy, value) == r::SubmitState::Failed);
    JAGE_CHECK(d->lost_reason().find("vkGetSemaphoreCounterValue") != std::string::npos);
    const auto before = d->refused_submits();
    JAGE_CHECK(d->submit(kGraphics, {}) == 0 && d->refused_submits() == before + 1);
    JAGE_CHECK(errors.errors() == 1 && d->gpu_errors() == 1);
}

JAGE_TEST(reference, vulkan_new_and_refused_images_start_undefined_and_retired_images_still_acquire) {
    auto dev = transfer_device();
    if (!dev) return;
    if (!report_of(*dev).transfer) dev = transfer_device("simulate");
    JAGE_CHECK(dev && report_of(*dev).transfer);
    if (!dev) return;
    auto& d = *dev;
    const auto bytes = upload_bytes(64 * 64 * 4, 17);
    r::BufferDesc bd;
    bd.memory = r::MemoryKind::Upload;
    bd.usage = r::BufferUsage::CopySource;
    bd.size = bytes.size();
    const auto from = d.create_buffer(bd, bytes);
    bd.memory = r::MemoryKind::Readback;
    bd.usage = r::BufferUsage::CopyDest;
    const auto to = d.create_buffer(bd);
    r::TextureDesc td;
    td.width = td.height = 64;
    td.usage = r::TextureUsage::Sampled | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;
    auto* copy = d.create_command_list(kCopy, "whole-image");
    auto* draw = d.create_command_list(kGraphics, "recorded-reader");
    const auto image = d.create_texture(td);
    d.wait_idle();
    const bool independent = d.capabilities().copy_queue_family != report_of(d).graphics_family;
    if (independent) r::vulkan_faults::hold_next_graphics_submit();
    const auto graphics = d.submit(kGraphics, {});
    r::vulkan_faults::TransferTrace trace;
    r::vulkan_faults::trace_transfers(&trace);
    const auto record = [&] {
        copy->begin();
        copy->copy_buffer_to_texture(from, 0, 256, image, {});
        copy->end();
    };
    record();
    JAGE_CHECK(trace.lists == 1);
    r::CommandList* const lists[] = {copy};
    const auto first = d.submit(kCopy, lists);
    JAGE_CHECK(first != 0 && trace.lists == 1 && trace.barriers.size() == 1 && trace.barriers.front().release);
    if (independent) {
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (d.submit_state(kCopy, first) == r::SubmitState::Pending && std::chrono::steady_clock::now() < limit) std::this_thread::yield();
        const bool finished = d.completed_value(kGraphics) < graphics && d.submit_state(kCopy, first) == r::SubmitState::Done;
        r::vulkan_faults::release_held_queue();
        JAGE_CHECK(finished);
    }
    JAGE_CHECK(d.submitted_value(kGraphics) == graphics && trace.discarded == 1);
    d.queue_wait(kGraphics, kCopy, first);
    JAGE_CHECK(read_texture(d, image, 64, 64, r::ResourceState::Common) == bytes);
    record();
    const auto refused = d.refused_submits();
    jage::core::ThreadErrorScope errors;
    r::vulkan_faults::fail_next_copy();
    JAGE_CHECK(d.submit(kCopy, lists) == 0 && d.refused_submits() == refused + 1);
    JAGE_CHECK(d.submit_state(kCopy, 0) == r::SubmitState::Failed);
    record();
    const auto retry = d.submit(kCopy, lists);
    JAGE_CHECK(retry > first && trace.discarded == 2);
    d.wait(kCopy, retry);
    draw->begin();
    const r::TextureBarrier start[] = {{image, r::ResourceState::Common, r::ResourceState::CopySource}};
    draw->barrier(start, {});
    draw->copy_texture_to_buffer(image, {}, to, 0, 256);
    draw->end();
    d.destroy(image);
    JAGE_CHECK(report_of(d).pending_ranges == 1);
    d.queue_wait(kGraphics, kCopy, retry);
    r::CommandList* const reader[] = {draw};
    d.wait(kGraphics, d.submit(kGraphics, reader));
    r::vulkan_faults::trace_transfers(nullptr);
    JAGE_CHECK(report_of(d).pending_ranges == 0 && !trace.barriers.empty() && !trace.barriers.back().release);
    const auto* read = static_cast<const std::uint8_t*>(d.map(to));
    JAGE_CHECK(read && std::memcmp(read, bytes.data(), bytes.size()) == 0);
    d.unmap(to);
    d.destroy_command_list(copy);
    d.destroy_command_list(draw);
    d.destroy(from);
    d.destroy(to);
    d.wait_idle();
    JAGE_CHECK(errors.errors() == 1 && report_of(d).validation_messages == 0);
}

JAGE_TEST(reference, vulkan_copy_submit_and_counter_failures_end_polling) {
    auto d = transfer_device();
    if (!d) return;
    jage::core::ThreadErrorScope errors;
    const auto first = d->submit(kCopy, {});
    d->wait(kCopy, first);
    JAGE_CHECK(first != 0 && d->submit_state(kCopy, first) == r::SubmitState::Done);
    r::vulkan_faults::fail_next_copy();
    std::uint64_t refused = first;
    JAGE_CHECK(!d->try_submit(kCopy, {}, refused));
    JAGE_CHECK(refused == 0 && d->submitted_value(kCopy) == first && d->submit_state(kCopy, refused) == r::SubmitState::Failed);
    JAGE_CHECK(d->submit_state(kCopy, first + 1) == r::SubmitState::Failed && d->submit_state(kCopy, first) == r::SubmitState::Done);
    d->wait(kCopy, first + 1);
    const auto next = d->submit(kCopy, {});
    JAGE_CHECK(next == first + 1);
    r::vulkan_faults::lose_at_copy_counter();
    JAGE_CHECK(d->submit_state(kCopy, next) == r::SubmitState::Failed);
    JAGE_CHECK(d->submit_state(kCopy, next) == r::SubmitState::Failed && !d->lost_reason().empty());
    JAGE_CHECK(d->gpu_errors() == 2 && errors.errors() == 2 && report_of(*d).validation_messages == 0);
}
#endif

#if defined(JAGE_RHI_VULKAN)
JAGE_TEST(reference, vulkan_copies_64_mib_beside_a_draw_from_the_same_page) {
    auto dev = transfer_device();
    if (!dev) return;
    auto& d = *dev;
    const auto& caps = d.capabilities();
    std::string option;
    const bool measure = platform::get_env("JAGE_VULKAN_MEASURE", option) && option == "1";
    const bool require_transfer = platform::get_env("JAGE_REQUIRE_TRANSFER", option) && option == "1";
    std::vector<r::ShaderBinding> vb, fb;
    const auto vs = r::testing::flat_shader(d, r::shader_target(d), "vsMain", r::ShaderStage::Vertex, vb);
    const auto fs = r::testing::flat_shader(d, r::shader_target(d), "fsMain", r::ShaderStage::Fragment, fb);
    const r::VertexAttribute attribute{0, r::VertexFormat::Float3, 0, 0, "POSITION", 0};
    const r::VertexBufferLayout layout{12, false, false};
    r::GraphicsPipelineDesc pd;
    pd.vertex = vs.get();
    pd.fragment = fs.get();
    pd.attributes = std::span(&attribute, 1);
    pd.vertex_buffers = std::span(&layout, 1);
    pd.raster.cull = r::CullMode::None;
    pd.color_formats[0] = r::Format::RGBA8Unorm;
    pd.name = "draw-during-copy";
    const auto pipe = d.create_graphics_pipeline(pd);
    JAGE_CHECK(pipe.valid());
    if (!pipe.valid()) return;
    const auto bytes = upload_bytes(64u << 20, 71);
    const std::uint64_t vertex_offset = bytes.size();
    r::BufferDesc bd;
    bd.memory = r::MemoryKind::Upload;
    bd.size = bytes.size();
    bd.usage = r::BufferUsage::CopySource;
    const auto upload = d.create_buffer(bd, bytes);
    bd.memory = r::MemoryKind::Device;
    bd.size += 256;
    bd.usage |= r::BufferUsage::CopyDest | r::BufferUsage::Vertex;
    const float vertices[] = {-1, -1, 0.5f, 1, -1, 0.5f, 0, 1, 0.5f};
    const auto page = d.create_buffer(bd);
    bd.size = sizeof(vertices);
    bd.memory = r::MemoryKind::Upload;
    bd.usage = r::BufferUsage::CopySource;
    const auto triangle = d.create_buffer(bd, {reinterpret_cast<const std::uint8_t*>(vertices), sizeof(vertices)});
    r::TextureDesc td;
    td.width = td.height = 512;
    td.usage = r::TextureUsage::RenderTarget | r::TextureUsage::CopySource;
    const auto target = d.create_texture(td);
    auto* graphics = d.create_command_list(kGraphics, "page-read");
    auto* copy = d.create_command_list(kCopy, "page-fill");
    const auto stamps = caps.timestamps ? d.create_query_pool(2) : r::QueryPoolHandle{};
    d.wait_idle();
    graphics->begin();
    graphics->copy_buffer(triangle, 0, page, vertex_offset, sizeof(vertices));
    const r::BufferBarrier ready[] = {{page, r::ResourceState::CopyDest, r::ResourceState::Common}};
    graphics->barrier({}, ready);
    d.wait(kGraphics, submit_list(d, graphics));
    const auto before = report_of(d);
    JAGE_CHECK(!require_transfer || (before.transfer && caps.copy_queue_family != before.graphics_family && caps.async_copy));
    const auto record_copy = [&] {
        copy->begin();
        copy->copy_buffer(upload, 0, page, 0, bytes.size());
        copy->end();
    };
    r::CommandList* const copies[] = {copy};
    if (before.graphics_family != caps.copy_queue_family) {
        r::vulkan_faults::hold_next_graphics_submit();
        const auto held = d.submit(kGraphics, {});
        record_copy();
        const auto sent = d.submit(kCopy, copies);
        const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (d.submit_state(kCopy, sent) == r::SubmitState::Pending && std::chrono::steady_clock::now() < limit) std::this_thread::yield();
        const bool independent = d.completed_value(kGraphics) < held && d.submit_state(kCopy, sent) == r::SubmitState::Done;
        r::vulkan_faults::release_held_queue();
        d.wait_idle();
        JAGE_CHECK(independent);
    }
    const int rounds = measure ? 35 : 2;
    std::vector<double> elapsed, gpu;
    std::uint64_t last = 0;
    for (int i = 0; i < rounds; ++i) {
        d.begin_frame();
        record_copy();
        graphics->begin();
        const r::TextureBarrier start[] = {{target, r::ResourceState::Common, r::ResourceState::RenderTarget}};
        graphics->barrier(start, {});
        r::RenderPassDesc pass;
        pass.color_count = 1;
        pass.colors[0].texture = target;
        if (stamps.valid()) { pass.timestamps = stamps; pass.timestamp_begin = 0; pass.timestamp_end = 1; }
        graphics->begin_render_pass(pass);
        graphics->set_pipeline(pipe);
        graphics->set_viewport({0, 0, 512, 512, 0, 1});
        graphics->set_scissor({0, 0, 512, 512});
        graphics->set_vertex_buffer(0, page, vertex_offset);
        const float push[] = {1, 0, 0, 1, 0, 0, 0, 0};
        graphics->push_constants({reinterpret_cast<const std::uint8_t*>(push), sizeof(push)});
        graphics->draw(3, 1, 0, 0);
        graphics->end_render_pass();
        const r::TextureBarrier end[] = {{target, r::ResourceState::RenderTarget, r::ResourceState::Common}};
        graphics->barrier(end, {});
        graphics->end();
        r::CommandList* const frame[] = {graphics};
        const auto begin = std::chrono::steady_clock::now();
        last = d.submit(kCopy, copies);
        const auto drawn = d.submit(kGraphics, frame);
        d.wait(kGraphics, drawn);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
        JAGE_CHECK(last != 0 && drawn != 0 && d.frame_stats().draws == 1);
        d.end_frame();
        d.wait(kCopy, last);
        if (i < (measure ? 5 : 1)) continue;
        elapsed.push_back(ms);
        std::uint64_t ticks[2]{};
        if (stamps.valid() && d.resolve_timestamps(stamps, ticks) && ticks[1] >= ticks[0]) gpu.push_back(static_cast<double>(ticks[1] - ticks[0]) / 1e6);
    }
    std::sort(elapsed.begin(), elapsed.end());
    std::sort(gpu.begin(), gpu.end());
    std::printf("    family %u, %zu frames with 64 MiB copies: frame median %.3f ms, worst %.3f ms, GPU draw median %.3f ms, worst %.3f ms\n",
                caps.copy_queue_family, elapsed.size(), elapsed[elapsed.size() / 2], elapsed.back(), gpu.empty() ? 0.0 : gpu[gpu.size() / 2], gpu.empty() ? 0.0 : gpu.back());
    if (measure && caps.timestamps) JAGE_CHECK(gpu.size() == elapsed.size());
    const auto after = report_of(d);
    if (before.transfer) JAGE_CHECK(after.transfer_submits >= before.transfer_submits + static_cast<std::uint64_t>(rounds));
    else JAGE_CHECK(after.graphics_copies >= before.graphics_copies + static_cast<std::uint64_t>(rounds));
    d.queue_wait(kGraphics, kCopy, last);
    JAGE_CHECK(read_buffer(d, page, bytes.size()) == bytes);
    const auto pixels = read_texture(d, target, 512, 512, r::ResourceState::Common);
    JAGE_CHECK(pixels[(256 * 512 + 256) * 4] == 255 && pixels[(256 * 512 + 1) * 4] == 0);
    if (stamps.valid()) d.destroy(stamps);
    d.destroy_command_list(graphics);
    d.destroy_command_list(copy);
    d.destroy(page);
    d.destroy(triangle);
    d.destroy(upload);
    d.destroy(target);
    d.destroy(pipe);
    d.wait_idle();
    JAGE_CHECK(d.gpu_errors() == 0 && report_of(d).validation_messages == 0);
}
#endif
