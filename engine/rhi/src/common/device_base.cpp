#include "device_base.hpp"
#include "device_refusal.hpp"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/core/platform_descriptor.hpp"
#include "jage/core/probes.hpp"
#include "jage/core/start_refusal.hpp"
#include "jage/rhi/gles.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::rhi {

static_assert(shaders::kMaxParameterBuffers == kMaxParameterBuffers && shaders::kBindlessWindowHandles == kBindlessWindowHandles);
static_assert(shaders::kMaxParameterTextures == kMaxParameterTextures && shaders::kMaxStorageTextures == kMaxStorageTextures);
static_assert(shaders::kBindlessTableTextures == kBindlessTableTextures && shaders::kBindlessTableBuffers == kBindlessTableBuffers && shaders::kBindlessTableSamplers == kBindlessTableSamplers);

namespace {
// The registered external backend (one per process); names are kept for the process lifetime.
struct ExternalSlot {
    std::mutex mutex;
    std::deque<std::string> names;
    std::deque<std::string> suffixes;
    std::string_view name;
    std::string_view reference_suffix;
    std::unique_ptr<Device> (*create)(const DeviceDesc&) = nullptr;
    bool native = false;
};
ExternalSlot& external_slot() {
    static ExternalSlot slot;
    return slot;
}
constinit thread_local bool t_in_build_registration = false;
// Runs the build's registration once before any query, so an explicit (un)registration has the last word.
void ensure_build_registrations() {
    if (t_in_build_registration) return;
    static std::once_flag once;
    std::call_once(once, [] {
        t_in_build_registration = true;
        register_build_backends();
        t_in_build_registration = false;
    });
}
}  // namespace

namespace {
bool valid_external_suffix_body(std::string_view body) noexcept {
    if (body.empty()) return false;
    const char first = body.front();
    if (!((first >= 'a' && first <= 'z') || (first >= '0' && first <= '9'))) return false;
    for (const char c : body) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) return false;
    }
    return body != "metal" && body != "d3d12" && body != "vulkan" && body != "gles" && body != "null";
}
}  // namespace

void register_external_backend(const ExternalBackendDesc& desc) {
    ensure_build_registrations();
    std::string suffix_error;
    {
        ExternalSlot& s = external_slot();
        std::lock_guard lock(s.mutex);
        const std::string_view wanted = desc.name.empty() ? std::string_view("external") : desc.name;
        std::string_view stored;
        for (const std::string& n : s.names) if (n == wanted) stored = n;
        if (stored.empty()) stored = s.names.emplace_back(wanted);
        std::string wanted_suffix;
        if (!desc.reference_suffix.empty()) {
            const std::string_view body = desc.reference_suffix.front() == '.' ? desc.reference_suffix.substr(1) : desc.reference_suffix;
            if (valid_external_suffix_body(body)) {
                wanted_suffix = "." + std::string(body);
            } else {
                suffix_error = "register_external_backend: invalid reference_suffix '" + std::string(desc.reference_suffix) + "' (must match [a-z0-9][a-z0-9_-]* and not name a built-in backend)";
                if (valid_external_suffix_body(wanted)) wanted_suffix = "." + std::string(wanted);
            }
        } else if (valid_external_suffix_body(wanted)) {
            wanted_suffix = "." + std::string(wanted);
        } else {
            suffix_error = "register_external_backend: backend name '" + std::string(wanted) + "' is not a valid reference suffix (set reference_suffix explicitly)";
        }
        std::string_view stored_suffix;
        if (!wanted_suffix.empty()) {
            for (const std::string& sf : s.suffixes) if (sf == wanted_suffix) stored_suffix = sf;
            if (stored_suffix.empty()) stored_suffix = s.suffixes.emplace_back(std::move(wanted_suffix));
        }
        s.name = stored;
        s.reference_suffix = stored_suffix;
        s.create = desc.create;
        s.native = desc.native;
    }
    if (!suffix_error.empty()) core::emit(core::Severity::Error, "rhi", suffix_error);
}
void unregister_external_backend() noexcept {
    ensure_build_registrations();
    ExternalSlot& s = external_slot();
    std::lock_guard lock(s.mutex);
    s.name = {};
    s.reference_suffix = {};
    s.create = nullptr;
    s.native = false;
}
namespace {
struct ExternalAvailability {
    bool registered = false;
    bool native = false;
};
ExternalAvailability external_availability() noexcept {
    ensure_build_registrations();
    ExternalSlot& s = external_slot();
    std::lock_guard lock(s.mutex);
    return {s.create != nullptr, s.create != nullptr && s.native};
}
}  // namespace

bool has_external_backend() noexcept {
    return external_availability().registered;
}
std::string_view external_reference_suffix() noexcept {
    ensure_build_registrations();
    ExternalSlot& s = external_slot();
    std::lock_guard lock(s.mutex);
    return s.create != nullptr ? s.reference_suffix : std::string_view{};
}

namespace {
std::atomic<std::uint64_t> g_compiled_objects{0}, g_from_source{0}, g_from_library{0}, g_pipelines{0};
std::atomic<std::int64_t> g_shader_ns{0}, g_pipeline_ns{0};
constinit thread_local int t_uncounted = 0;
constinit thread_local int t_no_shader_taken = 0;
}  // namespace
NoShaderTakenAhead::NoShaderTakenAhead(bool on) noexcept : on_(on) { if (on_) ++t_no_shader_taken; }
NoShaderTakenAhead::~NoShaderTakenAhead() { if (on_) --t_no_shader_taken; }
std::uint64_t compiled_objects() noexcept { return g_compiled_objects.load(std::memory_order_relaxed); }
UncountedCompiles::UncountedCompiles() noexcept { ++t_uncounted; }
UncountedCompiles::~UncountedCompiles() { --t_uncounted; }
bool compiles_uncounted() noexcept { return t_uncounted != 0; }
CompileStats compile_stats() noexcept {
    CompileStats s;
    s.shaders_from_source = g_from_source.load(std::memory_order_relaxed);
    s.shaders_from_library = g_from_library.load(std::memory_order_relaxed);
    s.pipelines = g_pipelines.load(std::memory_order_relaxed);
    s.shader_ns = g_shader_ns.load(std::memory_order_relaxed);
    s.pipeline_ns = g_pipeline_ns.load(std::memory_order_relaxed);
    return s;
}
bool has_metal_library_magic(std::span<const std::uint8_t> code) noexcept { return code.size() >= 4 && code[0] == 'M' && code[1] == 'T' && code[2] == 'L' && code[3] == 'B'; }
bool is_metal_library(std::span<const std::uint8_t> code) noexcept {
    if (code.size() < 24 || !has_metal_library_magic(code)) return false;
    std::uint64_t size = 0;
    for (std::size_t i = 0; i < 8; ++i) size |= static_cast<std::uint64_t>(code[16 + i]) << (8 * i);
    return size == code.size();
}
std::vector<std::string> metal_compile_arguments(std::string_view minimum_system) {
    // MetalDevice::create_shader compiles source with the same language, math mode and single-precision functions
    return {"-std=metal3.2", "-mmacosx-version-min=" + std::string(minimum_system), "-fmetal-math-mode=fast", "-fmetal-math-fp32-functions=fast", "-fpreserve-invariance", "-w"};
}
void CompiledObject::start(bool shader) noexcept {
    shader_ = shader;
    start_ns_ = platform::monotonic_ns();
}
CompiledObject::~CompiledObject() {
    keep_record();
    if (t_uncounted != 0 || listed_) return;
    note_made();
    if (handed_) return;
    const std::int64_t spent = platform::monotonic_ns() - start_ns_;
    if (shader_) {
        (source_ ? g_from_source : g_from_library).fetch_add(1, std::memory_order_relaxed);
        g_shader_ns.fetch_add(spent, std::memory_order_relaxed);
    } else {
        g_pipelines.fetch_add(1, std::memory_order_relaxed);
        g_pipeline_ns.fetch_add(spent, std::memory_order_relaxed);
    }
    g_compiled_objects.fetch_add(1, std::memory_order_relaxed);
}

namespace {
constinit thread_local const InlineLazyPipelines* t_inline_pipelines = nullptr;

// The threads that make LazyPipelines and run OffFrameBuilds off the frame.
struct LazyWorker {
    std::mutex mutex;
    std::condition_variable wake, done;
    std::deque<const LazyPipeline*> queue;
    std::set<const LazyPipeline*> queued;
    std::deque<OffFrameBuild*> builds;
    std::vector<const void*> current;  // what the threads make
    std::uint64_t asked = 0;
    std::atomic<std::uint64_t> made{0};
    bool started = false;
    std::vector<platform::ThreadHandle> threads;
    void run();
    [[nodiscard]] bool makes(const void* p) const { return std::find(current.begin(), current.end(), p) != current.end(); }
    bool start_locked() {
        if (std::exchange(started, true)) return !threads.empty();
        for (std::uint32_t i = lazy_threads(); i != 0; --i) {
            platform::ThreadHandle t{};
            if (!platform::start_thread_with_stack(platform::ThreadKind::Service, platform::kJobWorkerStackBytes, [](void* self) { static_cast<LazyWorker*>(self)->run(); }, this, t)) break;
            threads.push_back(t);
        }
        if (threads.empty()) core::emit(core::Severity::Error, "rhi", "no thread for the lazy pipelines started: pipelines are made at their first use");
        return !threads.empty();
    }
    void forget(const void* p) {
        std::unique_lock lock(mutex);
        done.wait(lock, [&] { return !makes(p); });
    }
};
// never destroyed: a LazyPipeline of a static owner may end after it, and the worker runs until the process ends
LazyWorker& lazy_worker() {
    static LazyWorker* const w = new LazyWorker;
    return *w;
}
void forget_lazy(const LazyPipeline* p) {
    LazyWorker& w = lazy_worker();
    {
        const std::lock_guard lock(w.mutex);
        if (w.queued.erase(p) != 0) std::erase(w.queue, p);
    }
    w.forget(p);
}
}  // namespace

struct OffFrameRunner {
    static void run(OffFrameBuild& b) {
        if (b.build_) b.build_();
        b.build_ = {};
        b.state_.store(2, std::memory_order_release);
    }
};

void LazyWorker::run() {
    platform::set_current_thread_name("jage-lazy-pipelines");
    (void)platform::set_current_thread_priority(platform::ThreadPriority::Low);
    std::unique_lock lock(mutex);
    while (true) {
        wake.wait(lock, [&] { return !queue.empty() || !builds.empty(); });
        const void* mine = nullptr;
        if (!builds.empty()) {
            OffFrameBuild* b = builds.front();
            builds.pop_front();
            current.push_back(mine = b);
            lock.unlock();
            OffFrameRunner::run(*b);
        } else {
            const LazyPipeline* p = queue.front();
            queue.pop_front();
            queued.erase(p);
            current.push_back(mine = p);
            lock.unlock();
            if (p->get().valid()) made.fetch_add(1, std::memory_order_relaxed);
        }
        lock.lock();
        std::erase(current, mine);
        done.notify_all();
    }
}

void set_lazy_pipelines_off_frame(const Device& device, bool on) {
    auto& requests = device.lazy_pipeline_requests_;
    if (on) {
        requests.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto count = requests.load(std::memory_order_relaxed);
    while (count != 0 && !requests.compare_exchange_weak(count, count - 1, std::memory_order_relaxed)) {}
}

void LazyPipelineRequest::reset(const Device* device) {
    if (device == device_) return;
    if (device_ != nullptr) set_lazy_pipelines_off_frame(*device_, false);
    device_ = device;
    if (device_ != nullptr) set_lazy_pipelines_off_frame(*device_, true);
}

InlineLazyPipelines::InlineLazyPipelines(const Device& device, InLine in_line) noexcept : device_(&device), previous_(std::exchange(t_inline_pipelines, this)), in_line_(in_line) {}
InlineLazyPipelines::~InlineLazyPipelines() { t_inline_pipelines = previous_; }

bool lazy_pipelines_off_frame(const Device& device) {
    for (auto* scope = t_inline_pipelines; scope != nullptr; scope = scope->previous_)
        if (scope->device_ == &device) return false;
    return device.lazy_pipeline_requests_.load(std::memory_order_relaxed) != 0;
}
bool leaves_lazy_line(const Device& device) {
    for (auto* scope = t_inline_pipelines; scope != nullptr; scope = scope->previous_)
        if (scope->device_ == &device) return scope->in_line_ == InlineLazyPipelines::InLine::Leave;
    return false;
}
std::uint64_t lazy_pipelines_made_off_frame() noexcept { return lazy_worker().made.load(std::memory_order_relaxed); }
std::uint32_t lazy_threads() { return std::clamp<std::uint32_t>(platform::usable_threads() / 4, 1, 4); }

LazyWork lazy_work() {
    LazyWorker& w = lazy_worker();
    const std::lock_guard lock(w.mutex);
    return {w.asked, w.queue.size() + w.builds.size() + w.current.size()};
}

namespace {
constinit thread_local std::uint64_t t_lazy_misses = 0;
bool lazy_miss() noexcept { ++t_lazy_misses; return false; }
}  // namespace
std::uint64_t lazy_misses() noexcept { return t_lazy_misses; }

namespace {
std::mutex g_refused_mutex;
std::string g_refused;
bool refused(std::string_view name) {
    const std::lock_guard lock(g_refused_mutex);
    return !g_refused.empty() && name.find(g_refused) != std::string_view::npos;
}
}  // namespace
void refuse_lazy_pipelines(std::string_view part) {
    const std::lock_guard lock(g_refused_mutex);
    g_refused = std::string(part);
}

bool OffFrameBuild::ready(const Device& device, std::function<void()> build) {
    const int state = state_.load(std::memory_order_acquire);
    if (state != 0) return state == 2 || lazy_miss();
    if (lazy_pipelines_off_frame(device) && start_on_worker(std::move(build))) return lazy_miss();
    if (build) build();
    state_.store(2, std::memory_order_release);
    return true;
}

bool OffFrameBuild::start_on_worker(std::function<void()>&& build) {
    LazyWorker& w = lazy_worker();
    {
        const std::lock_guard lock(w.mutex);
        if (started()) return true;
        if (!w.start_locked()) return false;
        build_ = std::move(build);
        state_.store(1, std::memory_order_release);
        w.builds.push_back(this);
        ++w.asked;
    }
    w.wake.notify_one();
    return true;
}

void OffFrameBuild::wait() const {
    if (state_.load(std::memory_order_acquire) != 1) return;
    LazyWorker& w = lazy_worker();
    std::unique_lock lock(w.mutex);
    w.done.wait(lock, [&] { return state_.load(std::memory_order_acquire) != 1; });
}

void OffFrameBuild::finish() {
    if (!pending()) return;
    const core::LoadWait waits("a program's build");
    LazyWorker& w = lazy_worker();
    {
        std::unique_lock lock(w.mutex);
        const auto it = std::find(w.builds.begin(), w.builds.end(), this);
        if (it == w.builds.end()) {
            w.done.wait(lock, [&] { return !pending(); });
            return;
        }
        w.builds.erase(it);
    }
    OffFrameRunner::run(*this);
    const std::lock_guard lock(w.mutex);  // a second thread that asked meanwhile waits on `done`
    w.done.notify_all();
}

void OffFrameBuild::reset() {
    LazyWorker& w = lazy_worker();
    std::unique_lock lock(w.mutex);
    std::erase(w.builds, this);
    w.done.wait(lock, [&] { return !w.makes(this); });
    build_ = {};
    state_.store(0, std::memory_order_release);
}

OffFrameBuild::~OffFrameBuild() {
    LazyWorker& w = lazy_worker();
    std::unique_lock lock(w.mutex);
    w.done.wait(lock, [&] { return !w.makes(this) && std::find(w.builds.begin(), w.builds.end(), this) == w.builds.end(); });
}

bool LazyPipeline::ready_off_frame() const {
    const int state = state_.load(std::memory_order_acquire);
    if (state == kMade) return true;
    if (state == kFailed || device_ == nullptr) return false;
    // one the device keeps ahead is taken now, no compile
    const bool here = !lazy_pipelines_off_frame(*device_);
    if ((here && !leaves_lazy_line(*device_)) || (compute_ ? device_->holds_ahead(compute_desc_) : device_->holds_ahead(graphics_))) return get().valid();
    LazyWorker& w = lazy_worker();
    if (here) {
        {
            const std::lock_guard lock(w.mutex);
            if (w.makes(this) || w.queued.contains(this)) return lazy_miss();
        }
        return get().valid();
    }
    {
        const std::lock_guard lock(w.mutex);
        if (w.makes(this) || !w.queued.insert(this).second) return lazy_miss();
        if (!w.start_locked()) { w.queued.erase(this); return false; }
        w.queue.push_back(this);
        ++w.asked;
    }
    w.wake.notify_one();
    return lazy_miss();
}

LazyPipeline::~LazyPipeline() { forget_lazy(this); }

void LazyPipeline::describe(Device& device, const GraphicsPipelineDesc& desc) {
    release();
    device_ = &device;
    compute_ = false;
    graphics_ = desc;
    graphics_.attributes = {};
    graphics_.vertex_buffers = {};
    name_ = std::string(desc.name);
    group_ = std::string(record_group());
    graphics_.name = name_;
    if (!desc.attributes.empty() || !desc.vertex_buffers.empty())
        core::emit(core::Severity::Error, "rhi", "the pipeline " + name_ + " is described with vertex input, which a pipeline made at its first use does not keep");
    record_ = describe_ahead(graphics_);
    state_.store(kWaiting, std::memory_order_release);
}

void LazyPipeline::describe(Device& device, const ComputePipelineDesc& desc) {
    release();
    device_ = &device;
    compute_ = true;
    compute_desc_ = desc;
    name_ = std::string(desc.name);
    group_ = std::string(record_group());
    compute_desc_.name = name_;
    record_ = describe_ahead(compute_desc_);
    state_.store(kWaiting, std::memory_order_release);
}

PipelineHandle LazyPipeline::get() const {
    const int state = state_.load(std::memory_order_acquire);
    if (state == kMade) return handle_;
    if (state == kFailed || device_ == nullptr) return {};
    const std::lock_guard lock(making_);
    if (state_.load(std::memory_order_acquire) != kWaiting) return handle_;
    handle_ = refused(name_) ? PipelineHandle{} : compute_ ? device_->create_compute_pipeline(compute_desc_) : device_->create_graphics_pipeline(graphics_);
    if (!handle_.valid()) core::emit(core::Severity::Error, "rhi", "the pipeline " + name_ + " was not created at its first use");
    else note_described_made(*device_, record_, true);
    state_.store(handle_.valid() ? kMade : kFailed, std::memory_order_release);
    return handle_;
}

void LazyPipeline::release() {
    forget_lazy(this);
    const std::lock_guard lock(making_);
    if (device_ != nullptr && handle_.valid()) {
        note_described_made(*device_, record_, false);
        device_->destroy(handle_);
    }
    handle_ = {};
    state_.store(kWaiting, std::memory_order_release);
}

bool parse_target_limits(std::string_view text, TargetLimits& out) noexcept {
    if (text == "none") out = TargetLimits::None;
    else if (text == "vulkan-core") out = TargetLimits::VulkanCore;
    else if (text == "gles30") out = TargetLimits::Gles30;
    else return false;
    return true;
}

std::string_view target_limits_name(TargetLimits limits) noexcept { return limits == TargetLimits::VulkanCore ? "vulkan-core" : limits == TargetLimits::Gles30 ? "gles30" : "none"; }

bool within_target_limits(TargetLimits limits, Format format, std::uint32_t usage) noexcept {
    if (limits == TargetLimits::None || (usage & TextureUsage::RenderTarget) == 0) return true;
    if (limits == TargetLimits::Gles30) {
        // OpenGL ES 3.0's colour-renderable formats, the host's BGRA frame retargeted to RGBA; no float target, which only an extension adds
        switch (format) {
            case Format::BGRA8Unorm: case Format::BGRA8Srgb: case Format::R8Unorm: case Format::RG8Unorm: case Format::RGBA8Unorm: case Format::RGBA8Srgb: case Format::RGB10A2Unorm:
            case Format::R16Uint: case Format::R32Uint: case Format::RG32Uint: case Format::RGBA32Uint: case Format::RGBA8Uint: return true;
            default: return false;
        }
    }
    // the colour attachments Vulkan's mandatory format tables require
    switch (format) {
        case Format::R8Unorm: case Format::RG8Unorm: case Format::RGBA8Unorm: case Format::RGBA8Srgb: case Format::BGRA8Unorm: case Format::BGRA8Srgb:
        case Format::R16Float: case Format::RG16Float: case Format::RGBA16Float: case Format::R16Uint: case Format::R32Float: case Format::RG32Float:
        case Format::RGBA32Float: case Format::R32Uint: case Format::RG32Uint: case Format::RGBA32Uint: case Format::RGB10A2Unorm: case Format::RGBA8Uint: return true;
        default: return false;
    }
}

bool Device::try_submit(QueueType queue, std::span<CommandList* const> lists, std::uint64_t& value) {
    const std::uint64_t refused = refused_submits();
    value = submit(queue, lists);
    return refused_submits() == refused && lost_reason().empty();
}

SubmitState Device::submit_state(QueueType queue, std::uint64_t value) const noexcept {
    if (!lost_reason().empty()) return SubmitState::Failed;
    return completed_value(queue) >= value ? SubmitState::Done : SubmitState::Pending;
}

BufferHandle create_drawn_buffer(Device& device, BufferDesc desc, std::span<const std::uint8_t> initial, MemoryKind* got) {
    desc.memory = drawn_memory(device);
    desc.may_fail = desc.memory == MemoryKind::Device;
    BufferHandle b = device.create_buffer(desc, initial);
    if (!b.valid() && desc.may_fail && device.lost_reason().empty()) {
        desc.memory = MemoryKind::Upload;
        desc.may_fail = false;
        b = device.create_buffer(desc, initial);
        if (b.valid() && !device.memory_full_told_.exchange(true))
            core::emit(core::Severity::Warning, "rhi", "the graphics memory is full: " + std::string(desc.name) + " of " + std::to_string((desc.size + (1u << 20) - 1) >> 20) + " MiB lies in the computer's memory, and what is drawn from there is slower");
    }
    if (got != nullptr) *got = desc.memory;
    return b;
}

bool Device::fill_buffer(BufferHandle h, std::uint64_t offset, std::span<const std::uint8_t> bytes) {
    if (!alive(h) || bytes.empty() || offset % 4 != 0 || bytes.size() % 4 != 0 || offset + bytes.size() > buffer_size(h)) {
        core::emit(core::Severity::Error, "rhi", "fill_buffer: the buffer is not alive or the range is empty, not of whole words or past its end");
        return false;
    }
    const BufferHandle staging = create_buffer({bytes.size(), BufferUsage::CopySource, MemoryKind::Upload, "fill-staging"}, bytes);
    CommandList* cl = staging.valid() ? create_command_list(QueueType::Graphics, "fill-buffer") : nullptr;
    if (cl == nullptr) { if (staging.valid()) destroy(staging); return false; }
    cl->begin();
    const BufferBarrier to_copy[] = {{h, ResourceState::Common, ResourceState::CopyDest}}, back[] = {{h, ResourceState::CopyDest, ResourceState::Common}};
    cl->barrier({}, to_copy);
    cl->copy_buffer(staging, 0, h, offset, bytes.size());
    cl->barrier({}, back);
    cl->end();
    CommandList* lists[] = {cl};
    const std::uint64_t value = submit(QueueType::Graphics, lists);
    destroy_command_list(cl);
    destroy(staging);
    // a reader on another queue runs after the copy
    queue_wait(QueueType::Compute, QueueType::Graphics, value);
    queue_wait(QueueType::Copy, QueueType::Graphics, value);
    return true;
}

std::string clear_at_creation_refusal(const TextureDesc& d, ResourceState after) {
    if (after != ResourceState::ShaderRead && after != ResourceState::RenderTarget) return "the state after the clear is ShaderRead or RenderTarget";
    if ((d.usage & TextureUsage::RenderTarget) == 0 || (d.usage & TextureUsage::Transient) != 0 || format_is_depth(d.format)) return "the texture is no colour render target that outlives its passes";
    if (d.type != TextureType::Texture2D || d.mips != 1 || d.layers != 1 || d.samples != 1) return "the texture is not 2D with one mip, layer and sample";
    return {};
}

bool Device::clear_at_creation(TextureHandle texture, ResourceState after) {
    const std::string why = alive(texture) ? clear_at_creation_refusal(texture_desc(texture), after) : std::string("the texture is not alive");
    if (!why.empty()) { core::emit(core::Severity::Error, "rhi", "clear_at_creation: " + why); return false; }
    CommandList* cl = create_command_list(QueueType::Graphics, "clear-at-creation");
    if (cl == nullptr) { core::emit(core::Severity::Error, "rhi", "clear_at_creation: no command list"); return false; }
    cl->begin();
    const TextureBarrier to_target[] = {{texture, ResourceState::Common, ResourceState::RenderTarget}};
    cl->barrier(to_target, {});
    RenderPassDesc rp;
    rp.name = "clear-at-creation";
    rp.color_count = 1;
    rp.colors[0].texture = texture;
    rp.colors[0].load = LoadOp::Clear;
    for (float& c : rp.colors[0].clear) c = 0.0f;
    cl->begin_render_pass(rp);
    cl->end_render_pass();
    if (after != ResourceState::RenderTarget) {
        const TextureBarrier to_after[] = {{texture, ResourceState::RenderTarget, after}};
        cl->barrier(to_after, {});
    }
    cl->end();
    CommandList* lists[] = {cl};
    const std::uint64_t value = submit(QueueType::Graphics, lists);
    destroy_command_list(cl);
    // a reader on another queue runs after the clear
    queue_wait(QueueType::Compute, QueueType::Graphics, value);
    queue_wait(QueueType::Copy, QueueType::Graphics, value);
    return true;
}

// framebufferColorSampleCounts' required minimum, so a census lists the same pipelines on any host
std::uint32_t target_sample_counts(TargetLimits limits, std::uint32_t sample_counts) noexcept { return limits != TargetLimits::None ? 1u | 4u : sample_counts; }

SwapchainPlan plan_swapchain(const SurfaceState& s, std::uint32_t width, std::uint32_t height, std::uint32_t images, bool pre_rotate) noexcept {
    SwapchainPlan p;
    const bool identity = (s.transforms & 1u) != 0;
    p.transform = pre_rotate || !identity ? s.current : 0u;
    if (p.transform == kMirroredTransform && identity) p.transform = 0;
    p.turns = p.transform < 4 ? p.transform : 0u;
    p.window_width = s.width == 0xFFFFFFFFu ? width : s.width;
    p.window_height = s.width == 0xFFFFFFFFu ? height : s.height;
    p.images = std::max(images, s.min_images);
    if (s.max_images != 0) p.images = std::min(p.images, s.max_images);
    if (p.window_width == 0 || p.window_height == 0) return p;
    const std::uint32_t max_w = std::max(s.min_width, s.max_width), max_h = std::max(s.min_height, s.max_height);
    // the surface reports its size in the display's current orientation; a turned image has the panel's own
    const bool swap = p.turns % 2 == 1;
    p.width = swap ? p.window_height : p.window_width;
    p.height = swap ? p.window_width : p.window_height;
    if (swap && identity && (p.width < s.min_width || p.width > max_w || p.height < s.min_height || p.height > max_h)) {
        // the turned size does not fit: the compositor turns the frame
        p.transform = p.turns = 0;
        p.width = p.window_width;
        p.height = p.window_height;
    }
    p.width = std::clamp(p.width, s.min_width, max_w);
    p.height = std::clamp(p.height, s.min_height, max_h);
    return p;
}

std::uint32_t supported_samples(const Capabilities& caps, std::uint32_t wanted) noexcept {
    const std::uint32_t asked = std::clamp(wanted, 1u, 8u);
    for (std::uint32_t n = 1; n <= 8; n *= 2)
        if (n >= asked && (caps.sample_counts & n) != 0) return n;
    for (std::uint32_t n = 8; n > 1; n /= 2)
        if (n < asked && (caps.sample_counts & n) != 0) return n;
    return 1;
}

bool CommandList::capture_vertices(PipelineHandle, std::span<const BufferHandle>, BufferHandle, std::uint64_t, std::uint32_t, std::uint32_t) {
    core::emit(core::Severity::Error, "rhi", "capture_vertices: this device has no vertex capture (Capabilities::vertex_capture)");
    return false;
}
bool refuse_capture_outputs(const GraphicsPipelineDesc& desc) {
    if (desc.capture_outputs.empty()) return false;
    core::emit(core::Severity::Error, "rhi", call_on("create_graphics_pipeline", desc.name) + ": capture_outputs on a device without vertex capture (Capabilities::vertex_capture)");
    return true;
}

std::string_view backend_name(Backend b) noexcept {
    switch (b) {
        case Backend::Null: return "null"; case Backend::Metal: return "metal"; case Backend::D3D12: return "d3d12"; case Backend::Vulkan: return "vulkan";
        case Backend::Gles: return "gles";
        case Backend::WebGpu: return "webgpu";
        case Backend::External: {
            ensure_build_registrations();
            ExternalSlot& s = external_slot();
            std::lock_guard lock(s.mutex);
            return s.create != nullptr ? s.name : std::string_view("external");
        }
    }
    return "unknown";
}
bool parse_backend(std::string_view name, Backend& out) noexcept {
    for (const Backend b : {Backend::Null, Backend::Metal, Backend::D3D12, Backend::Vulkan, Backend::Gles, Backend::WebGpu})
        if (name == backend_name(b)) { out = b; return true; }
    if (has_external_backend() && (name == backend_name(Backend::External) || name == "external")) { out = Backend::External; return true; }
    return false;
}
std::uint32_t vertex_format_size(VertexFormat f) noexcept {
    switch (f) {
        case VertexFormat::Float: return 4; case VertexFormat::Float2: return 8; case VertexFormat::Float3: return 12; case VertexFormat::Float4: return 16;
        case VertexFormat::UByte4Norm: return 4; case VertexFormat::UShort2: return 4; case VertexFormat::UInt: return 4; case VertexFormat::Half2: return 4; case VertexFormat::Half4: return 8;
        case VertexFormat::Byte4Norm: return 4; case VertexFormat::Short2Norm: return 4; case VertexFormat::Short4Norm: return 8; case VertexFormat::UShort2Norm: return 4; case VertexFormat::UShort4Norm: return 8;
    }
    return 0;
}
void mip_extent(const TextureDesc& d, std::uint32_t mip, std::uint32_t& w, std::uint32_t& h, std::uint32_t& depth) noexcept {
    w = std::max(1u, d.width >> mip);
    h = std::max(1u, d.height >> mip);
    depth = d.type == TextureType::Texture3D ? std::max(1u, d.depth >> mip) : 1u;
}
std::uint32_t texture_layers(const TextureDesc& d) noexcept {
    if (d.type == TextureType::Texture3D) return 1;
    return std::max(1u, d.layers) * (d.type == TextureType::TextureCube ? 6u : 1u);
}
bool resolve_range(const TextureDesc& d, const TextureRange& in, TextureRange& out) noexcept {
    const std::uint32_t mips = std::max(1u, d.mips), layers = texture_layers(d);
    if (in.mip >= mips || in.layer >= layers) return false;
    out.mip = in.mip;
    out.layer = in.layer;
    out.mips = in.mips == kRemaining ? mips - in.mip : in.mips;
    out.layers = in.layers == kRemaining ? layers - in.layer : in.layers;
    return out.mips != 0 && out.layers != 0 && out.mips <= mips - in.mip && out.layers <= layers - in.layer;
}
bool whole_range(const TextureDesc& d, const TextureRange& resolved) noexcept {
    return resolved.mip == 0 && resolved.layer == 0 && resolved.mips == std::max(1u, d.mips) && resolved.layers == texture_layers(d);
}
bool storage_floor(Format format, bool read) noexcept {
    switch (format) {
        case Format::R32Float: case Format::R32Uint: return true;
        case Format::RGBA8Unorm: case Format::RGBA8Uint: case Format::RGBA16Float: case Format::RG32Float: case Format::RGBA32Float: case Format::RG32Uint: case Format::RGBA32Uint: return !read;
        default: return false;
    }
}
std::string parameter_texture_error(const TextureDesc& d, BindingKind kind, const TextureRange& resolved) {
    const std::string name = d.name.empty() ? std::string("a texture") : "the texture " + std::string(d.name);
    if (kind == BindingKind::Texture) {
        if ((d.usage & TextureUsage::Sampled) == 0) return "set_parameter_texture: " + name + " has no Sampled usage";
        if (d.samples > 1) return "set_parameter_texture: " + name + " is multisampled";
        return {};
    }
    if (kind != BindingKind::StorageTexture) return "set_parameter_texture: the kind is neither Texture nor StorageTexture";
    if ((d.usage & TextureUsage::Storage) == 0) return "set_parameter_texture: " + name + " has no Storage usage";
    if (resolved.mips != 1) return "set_parameter_texture: a storage view of " + name + " takes one mip";
    if (format_is_depth(d.format) || format_is_compressed(d.format) || format_info(d.format).srgb) return "set_parameter_texture: " + name + " has a format shaders cannot write";
    return {};
}

core::TextureKind bound_texture_kind(const TextureDesc& d, BindingKind kind, const TextureRange& resolved) noexcept {
    using S = core::TextureShape;
    const bool array = d.type == TextureType::Texture2DArray || d.type == TextureType::TextureCube;
    S shape = array ? S::Texture2DArray : S::Texture2D;
    if (d.samples > 1) shape = array ? S::Texture2DMSArray : S::Texture2DMS;
    else if (d.type == TextureType::Texture3D) shape = S::Texture3D;
    else if (d.type == TextureType::TextureCube && kind == BindingKind::Texture && resolved.layer == 0 && resolved.layers == texture_layers(d)) shape = d.layers > 1 ? S::TextureCubeArray : S::TextureCube;
    return {shape, format_is_integer(d.format) ? core::TextureValue::Uint : core::TextureValue::Float};
}

std::vector<DeclaredParameterTexture> declared_parameter_textures(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b) {
    std::vector<DeclaredParameterTexture> out;
    for (const std::span<const ShaderBinding> list : {a, b}) {
        for (const ShaderBinding& s : list) {
            if ((s.kind != BindingKind::Texture && s.kind != BindingKind::StorageTexture) || s.set != 0 || s.texture.shape == core::TextureShape::Unknown || is_engine_binding(s.name)) continue;
            const bool seen = std::any_of(out.begin(), out.end(), [&](const DeclaredParameterTexture& d) { return d.kind == s.kind && d.slot == s.slot && d.texture == s.texture; });
            if (!seen) out.push_back(DeclaredParameterTexture{s.kind, s.slot, s.texture, std::string(s.name)});
        }
    }
    return out;
}

namespace {
std::string texture_kind_text(core::TextureKind k) {
    static constexpr std::string_view kShapes[] = {"texture", "2D texture", "2D array texture", "3D texture", "cube texture", "cube array texture", "multisampled 2D texture", "multisampled 2D array texture"};
    static constexpr std::string_view kValues[] = {"", " of floats", " of signed integers", " of unsigned integers"};
    return "a " + std::string(kShapes[static_cast<std::size_t>(k.shape)]) + std::string(kValues[static_cast<std::size_t>(k.value)]);
}
}  // namespace

bool DeviceBase::check_texture_kind(std::string_view pipeline, std::span<const DeclaredParameterTexture> declared, BindingKind kind, std::uint32_t slot, const TextureDesc& d,
                                    const TextureRange& resolved) const {
    const core::TextureKind bound = bound_texture_kind(d, kind, resolved);
    for (const DeclaredParameterTexture& p : declared) {
        if (p.slot != slot || p.kind != kind) continue;
        if (p.texture.shape == bound.shape && (p.texture.value == bound.value || p.texture.value == core::TextureValue::Unknown)) continue;
        if (std::atomic_ref<std::uint8_t>(p.reported).exchange(1, std::memory_order_relaxed) != 0) return false;
        return fail("set_parameter_texture: the pipeline " + (pipeline.empty() ? std::string("(unnamed)") : std::string(pipeline)) + (kind == BindingKind::StorageTexture ? " writes slot " : " reads slot ") +
                    std::to_string(slot) + " (" + p.name + ") as " + texture_kind_text(p.texture) + ", the texture " + (d.name.empty() ? std::string("(unnamed)") : std::string(d.name)) + " binds as " +
                    texture_kind_text(bound) + " (" + std::string(format_name(d.format)) + "): its draws and dispatches are skipped (manual 08)");
    }
    return true;
}

bool DeviceBase::check_texture_extent(const TextureDesc& d) const {
    const bool volume = d.type == TextureType::Texture3D, layered = d.type == TextureType::Texture2DArray || d.type == TextureType::TextureCube;
    if ((layered || d.layers <= 1) && (volume || d.depth <= 1)) return true;
    const std::string what = "create_texture " + (d.name.empty() ? std::string("(unnamed)") : std::string(d.name)) + ": ";
    if (!layered && d.layers > 1) return fail(what + (volume ? "a 3D" : "a 2D") + " texture has one layer, the description asks for " + std::to_string(d.layers) + "; layers need TextureType::Texture2DArray or TextureCube");
    return fail(what + "only a 3D texture has depth, the description asks for " + std::to_string(d.depth) + " slices; they need TextureType::Texture3D");
}

std::uint64_t mip_bytes(const TextureDesc& d, std::uint32_t mip, std::uint32_t& row_pitch) noexcept {
    std::uint32_t w, h, depth;
    mip_extent(d, mip, w, h, depth);
    const FormatInfo& fi = format_info(d.format);
    if (fi.compressed) {
        const std::uint32_t bw = (w + fi.block_w - 1) / fi.block_w, bh = (h + fi.block_h - 1) / fi.block_h;
        row_pitch = bw * fi.bytes;
        return static_cast<std::uint64_t>(row_pitch) * bh * depth;
    }
    row_pitch = w * fi.bytes;
    return static_cast<std::uint64_t>(row_pitch) * h * depth;
}

std::uint64_t computed_texture_bytes(const TextureDesc& desc) noexcept {
    std::uint64_t bytes = 0;
    for (std::uint32_t m = 0; m < desc.mips; ++m) {
        std::uint32_t pitch = 0;
        bytes += mip_bytes(desc, m, pitch);
    }
    const std::uint64_t layers = desc.type == TextureType::Texture3D ? 1ull : static_cast<std::uint64_t>(texture_layers(desc));
    return bytes * layers * static_cast<std::uint64_t>(std::max(1u, desc.samples));
}

Backend native_backend() noexcept {
    ensure_build_registrations();
    {
        ExternalSlot& s = external_slot();
        std::lock_guard lock(s.mutex);
        if (s.create != nullptr && s.native) return Backend::External;
    }
    namespace d = core::platform_descriptor;
    if constexpr (d::kGraphics == "metal") return Backend::Metal;
    else if constexpr (d::kGraphics == "d3d12") return Backend::D3D12;
    else if constexpr (d::kGraphics == "vulkan") return Backend::Vulkan;
#if defined(JAGE_RHI_WEBGPU)
    else if constexpr (d::kGraphics == "webgpu") return Backend::WebGpu;
#endif
    else return Backend::Null;
}

#if !defined(JAGE_RHI_VULKAN) && !defined(JAGE_RHI_D3D12)
ValidationCount validation_count_in_process() noexcept { return {}; }
#endif

namespace {
std::atomic<std::uint64_t> g_pipeline_failures{0};
}  // namespace
void note_pipeline_failure() noexcept { g_pipeline_failures.fetch_add(1, std::memory_order_relaxed); }

namespace {
// Where a test holds one thread: the first that passes while it is armed takes the hold and waits for its release.
class HoldPoint {
public:
    void pass() {
        if (state_.load(std::memory_order_acquire) != Armed) return;
        std::unique_lock lock(mutex_);
        int armed = Armed;
        if (!state_.compare_exchange_strong(armed, Holding, std::memory_order_acq_rel)) return;
        released_.wait(lock, [this] { return release_; });
        release_ = false;
        state_.store(Free, std::memory_order_release);
        released_.notify_all();
    }
    void arm() noexcept { state_.store(Armed, std::memory_order_release); }
    [[nodiscard]] bool holds() const noexcept { return state_.load(std::memory_order_acquire) == Holding; }
    void release() {
        std::unique_lock lock(mutex_);
        int armed = Armed;
        if (state_.compare_exchange_strong(armed, Free, std::memory_order_acq_rel) || !holds()) return;
        release_ = true;
        released_.notify_all();
        released_.wait(lock, [this] { return !holds(); });
    }

private:
    enum State : int { Free = 0, Armed = 1, Holding = 2 };
    std::atomic<int> state_{Free};
    std::mutex mutex_;
    std::condition_variable released_;
    bool release_ = false;  // under mutex_
};
HoldPoint g_make_hold, g_store_hold;
}  // namespace

void pipeline_make_point() { g_make_hold.pass(); }
void pipeline_store_point() { g_store_hold.pass(); }

namespace pipeline_faults {
void hold_next_make() noexcept { g_make_hold.arm(); }
bool make_held() noexcept { return g_make_hold.holds(); }
void release_held_make() { g_make_hold.release(); }
void hold_next_store() noexcept { g_store_hold.arm(); }
bool store_held() noexcept { return g_store_hold.holds(); }
void release_held_store() { g_store_hold.release(); }
}  // namespace pipeline_faults
std::uint64_t pipeline_failures_in_process() noexcept { return g_pipeline_failures.load(std::memory_order_relaxed); }

namespace external_faults {
namespace {
std::atomic<bool> g_refuse_pipeline{false};
}  // namespace
void refuse_next_graphics_pipeline() noexcept { g_refuse_pipeline.store(true, std::memory_order_release); }
bool take_refuse_next_graphics_pipeline() noexcept { return g_refuse_pipeline.exchange(false, std::memory_order_acq_rel); }
}  // namespace external_faults

bool native_devices_hidden() noexcept {
    std::string v;
    return platform::get_fault_switch("JAGE_RHI_NO_NATIVE_DEVICE", v) && v == "1";
}

namespace {
constinit thread_local std::optional<std::string> t_native_failure;
constinit thread_local std::optional<DeviceRefusal> t_native_refusal;
}  // namespace

void note_native_device_failure(std::string reason, DeviceRefusal person) {
    if (reason.empty()) t_native_failure.reset();
    else t_native_failure = std::move(reason);
    if (person.empty()) t_native_refusal.reset();
    else t_native_refusal = std::move(person);
}

DeviceRefusal device_refusal() {
    if (native_devices_hidden() || native_backend() == Backend::External) return {};
#if defined(JAGE_RHI_VULKAN)
    if constexpr (core::platform_descriptor::kName == "linux") return vulkan_refusal(vulkan_start_facts());
#endif
    return t_native_refusal ? *t_native_refusal : DeviceRefusal{};
}

std::string no_native_device_message() {
    namespace d = core::platform_descriptor;
    std::string out = "no native graphics device (";
    if (native_backend() == Backend::External) {
        out += backend_name(Backend::External);
    } else if constexpr (d::kGraphics == "metal") out += "Metal";
    else if constexpr (d::kGraphics == "d3d12") out += "Direct3D 12";
    else if constexpr (d::kGraphics == "vulkan") out += "Vulkan";
    else out += "none in this build";
    out += ") on this machine";
    if (native_devices_hidden()) return out + ": JAGE_RHI_NO_NATIVE_DEVICE=1 hides it";
#if defined(JAGE_RHI_VULKAN)
    // a desktop Linux is where a player meets a missing driver and can install one
    if constexpr (d::kName == "linux") out += ": " + vulkan_absence_text() + ". Install the current driver of the graphics card: Mesa's Vulkan drivers (AMD, Intel; the package mesa-vulkan-drivers or vulkan-radeon) or NVIDIA's own";
#endif
    if (t_native_failure) out += ": " + *t_native_failure;
    return out;
}

std::string device_absence() {
    if (native_devices_hidden()) return no_native_device_message() + ". Run without it to draw";
    return t_native_failure ? *t_native_failure : no_native_device_message();
}

std::vector<Backend> available_backends() {
    std::vector<Backend> out{Backend::Null};
    const bool hidden = native_devices_hidden();
    const ExternalAvailability ext = external_availability();
    if (ext.registered && !(hidden && ext.native)) out.push_back(Backend::External);
    if (hidden) return out;
#if defined(__APPLE__)
    out.push_back(Backend::Metal);
#endif
#if defined(_WIN32)
    out.push_back(Backend::D3D12);
#endif
#if defined(JAGE_RHI_VULKAN)
    if (vulkan_device_present()) out.push_back(Backend::Vulkan);
#endif
    // the OpenGL ES device is made by name only (DeviceDesc::backend = Gles): it is never the native pick, so it is not listed here
    return out;
}

namespace {
// Bindless texture 0 is the device's own white 1x1 texture for its whole life: a record's texture field 0 means "none" and reads it.
void install_white_texture(Device& device) {
    const Capabilities& caps = device.capabilities();
    if (!caps.bindless || caps.bindless_textures == 0) return;
    if (device.bindless_alias(0, kBindlessGlobalWindow) == 0) return;  // a device built on another one already holds it
    TextureDesc td;
    td.width = td.height = 1;
    td.format = Format::RGBA8Unorm;
    td.usage = TextureUsage::Sampled | TextureUsage::Bindless | TextureUsage::CopyDest;
    td.residency = BindlessResidency::Global;
    td.name = "bindless-white";
    const std::uint8_t white[4] = {255, 255, 255, 255};
    const TextureHandle texture = device.create_texture(td, white);
    if (!texture.valid() || device.bindless_index(texture) != 0) {
        core::emit(core::Severity::Error, "rhi", "the device could not place its white texture at bindless index 0");
        return;
    }
    CommandList* list = device.create_command_list(QueueType::Graphics, "bindless-white");
    if (list == nullptr) return;
    const TextureBarrier to_read{texture, ResourceState::CopyDest, ResourceState::ShaderRead};
    list->begin();
    list->barrier({&to_read, 1}, {});
    list->end();
    CommandList* lists[] = {list};
    device.wait(QueueType::Graphics, device.submit(QueueType::Graphics, lists));
    device.destroy_command_list(list);
}

std::unique_ptr<Device> make_device(const DeviceDesc& asked) {
    DeviceDesc desc = asked;
    desc.bindless_textures = std::min(desc.bindless_textures, kBindlessTableTextures - 1);
    desc.bindless_buffers = std::min(desc.bindless_buffers, kBindlessTableBuffers - 1);
    desc.bindless_samplers = std::min(desc.bindless_samplers, kBindlessTableSamplers - 1);
    Backend b = desc.backend;
    if (b == Backend::Null && desc.prefer_native) b = native_backend();
#if defined(JAGE_RHI_GLES)
    if (desc.backend == Backend::Null && desc.prefer_native && is_gl_class(desc.device_class)) b = Backend::Gles;  // a native pick under a GL class
#endif
    std::unique_ptr<Device> d;
    const bool hidden = native_devices_hidden();
    switch (b) {
        case Backend::External: {
            std::unique_ptr<Device> (*create)(const DeviceDesc&) = nullptr;
            bool is_native = false;
            ensure_build_registrations();
            {
                ExternalSlot& s = external_slot();
                std::lock_guard lock(s.mutex);
                create = s.create;
                is_native = s.native;
            }
            if (create != nullptr && !(hidden && is_native)) d = create(desc);
            break;
        }
#if defined(__APPLE__)
        case Backend::Metal: if (!hidden) d = create_metal_device(desc); break;
#endif
#if defined(_WIN32)
        case Backend::D3D12: if (!hidden) d = create_d3d12_device(desc); break;
#endif
#if defined(JAGE_RHI_VULKAN)
        // a native pick on a machine without a Vulkan device takes the null device without trying
        case Backend::Vulkan: if (!hidden && (desc.backend == Backend::Vulkan || vulkan_device_present())) d = create_vulkan_device(desc); break;
#endif
#if defined(JAGE_RHI_GLES)
        case Backend::Gles: if (!hidden) d = create_gles_device(desc); break;
#endif
#if defined(JAGE_RHI_WEBGPU)
        case Backend::WebGpu: if (!hidden) d = create_webgpu_device(desc); break;
#endif
        case Backend::Null: return create_null_device(desc);
        default: break;
    }
    if (d == nullptr) {
        if (desc.backend != Backend::Null) {
            core::emit(core::Severity::Error, "rhi", hidden ? "the requested backend is not available on this machine (JAGE_RHI_NO_NATIVE_DEVICE=1 hides it)" : "the requested backend is not available on this machine");
            return nullptr;
        }
        core::emit(core::Severity::Warning, "rhi", hidden ? "no native device (JAGE_RHI_NO_NATIVE_DEVICE=1); using the null backend" : "no native device; using the null backend");
        core::note_not_drawn(hidden || b != Backend::Gles ? device_absence() : "no OpenGL ES 3 driver for the GL class asked for. Install one or run without JAGE_RHI_DEVICE_CLASS");
        // a GL class is no native device: JAGE_REQUIRE_GLES declares its driver
        if (!hidden && b != Backend::Gles) core::report_start_refusal(core::StartKind::GraphicsDevice, t_native_failure ? std::string_view(*t_native_failure) : "the null backend took the native device's place");
        return create_null_device(desc);
    }
    return d;
}
}  // namespace

std::unique_ptr<Device> create_device(const DeviceDesc& desc) {
    std::string error;
    const DeviceClass forced = forced_device_class(desc, error);
    if (!error.empty()) { core::emit(core::Severity::Error, "rhi", error); return nullptr; }
    const std::string profile = forced_limit_profile(desc);
    DeviceDesc resolved = desc;
    resolved.device_class = forced;
    resolved.limit_profile = profile;
    if (process_facts_probe() == FactsProbe::Minimal) resolved.facts_probe = FactsProbe::Minimal;
    std::unique_ptr<Device> d = make_device(resolved);
    if (d == nullptr) return nullptr;
    std::vector<std::string> off = forced_capabilities_off(desc);
    std::uint32_t families = 0;
    std::erase_if(off, [&](const std::string& o) { const std::uint32_t bit = format_family_bit(o); families |= bit; return bit != 0; });
    if (!d->restrict_to_class(forced, profile, off, error)) { core::emit(core::Severity::Error, "rhi", error); return nullptr; }
    d->turn_format_family_off(families);
    install_white_texture(*d);
    return d;
}

std::uint32_t format_family_bit(std::string_view name) noexcept { return name == "astc" ? kFormatFamilyAstc : name == "etc2" ? kFormatFamilyEtc2 : 0u; }

std::uint32_t Device::compiles_at_once() const noexcept { return platform::usable_threads(); }

bool Device::format_family_off(Format format) const noexcept {
    return ((formats_off_ & kFormatFamilyAstc) != 0 && format_is_astc(format)) || ((formats_off_ & kFormatFamilyEtc2) != 0 && format_is_etc2(format));
}

ReadbackTicket Device::request_readback(BufferHandle h) {
    static std::atomic<std::uint64_t> next{1};
    if (!alive(h)) { core::emit(core::Severity::Error, "rhi", "request_readback: buffer handle is not alive"); return {}; }
    return ReadbackTicket{next.fetch_add(1, std::memory_order_relaxed)};
}

const DeviceFacts& Device::facts() const noexcept {
    static const DeviceFacts none;
    return none;
}

bool Device::restrict_to_class(DeviceClass cls, std::string_view limit_profile, std::span<const std::string> off, std::string& error) {
    if ((cls == DeviceClass::None || cls == DeviceClass::Heap) && limit_profile.empty() && off.empty()) return true;
    error = "the " + std::string(backend_name(capabilities().backend)) + " device runs vk13-heap only and takes no limit profile or capability off";
    return false;
}

std::span<const DeviceClass> DeviceBase::runnable_classes() const noexcept { return backend_classes(capabilities().backend); }

bool DeviceBase::supports_format(Format format, std::uint32_t usage) const noexcept {
    const std::size_t i = static_cast<std::size_t>(format);
    if (format == Format::Unknown || i >= static_cast<std::size_t>(Format::Count) || format_family_off(format) || !within_target_limits(desc_.target_limits, format, usage)) return false;
    if ((usage & TextureUsage::StorageRead) != 0 && (usage & TextureUsage::Storage) == 0) return false;
    if ((usage & TextureUsage::SampledLinear) != 0 && (usage & TextureUsage::Sampled) == 0) return false;
    if ((usage & TextureUsage::Storage) != 0 && (format_is_depth(format) || format_is_compressed(format) || format_info(format).srgb)) return false;
    if ((usage & TextureUsage::DepthStencil) != 0 && !format_is_depth(format)) return false;
    if ((usage & TextureUsage::RenderTarget) != 0 && (format_is_depth(format) || format_is_compressed(format))) return false;
    return supports_format_backend(format, usage);
}

bool DeviceBase::restrict_to_class(DeviceClass cls, std::string_view limit_profile, std::span<const std::string> off, std::string& error) {
    const LimitProfile* profile = nullptr;
    if (!limit_profile.empty() && (profile = find_limit_profile(limit_profile)) == nullptr) {
        error = "no limit profile " + std::string(limit_profile) + " (";
        for (const LimitProfile& p : limit_profiles()) error += std::string(p.name) + (&p == &limit_profiles().back() ? ")" : ", ");
        return false;
    }
    const bool has_facts = facts_.vulkan || facts_.gles || facts_.webgpu;
    const DeviceFacts facts = profile != nullptr ? limited_facts(facts_, *profile) : facts_;
    const bool forced = cls != DeviceClass::None;
    if (!forced) cls = native_class();
    const std::span<const DeviceClass> runnable = runnable_classes();
    const std::string backend(backend_name(capabilities().backend));
    if (cls != DeviceClass::None && std::find(runnable.begin(), runnable.end(), cls) == runnable.end()) {
        error = "the " + backend + " device runs";
        for (const DeviceClass c : runnable) error += " " + std::string(device_class_name(c));
        error += ", not " + std::string(device_class_name(cls));
        return false;
    }
    if (forced && has_facts && !meets_class(cls, facts)) {
        error = "the " + backend + " device cannot take " + std::string(device_class_name(cls)) + ": it lacks " + missing_requirements(cls, facts);
        return false;
    }
    Capabilities* caps = class_capabilities();
    if (caps == nullptr) return Device::restrict_to_class(cls, limit_profile, off, error);
    apply_class_capabilities(*caps, cls, facts);
    if (profile != nullptr) apply_limit_profile(*caps, *profile);
    for (const std::string& o : off)
        if (!turn_capability_off(*caps, o)) { error = "no capability " + o + " to turn off"; return false; }
    if (desc_.target_limits == TargetLimits::VulkanCore) caps->device_scope_atomics = false;
    if (desc_.target_limits == TargetLimits::Gles30) {
        // gl30's forms on a census device of another API; its binding model and storage reads stay, as the host's shaders need them
        caps->compute = caps->compute_buffers = caps->storage_textures = caps->fragment_storage_textures = false;
        caps->indirect_draws = caps->draw_count = caps->async_compute = caps->mesh_shaders = caps->raytracing = caps->hdr_targets = false;
        caps->max_compute_invocations = caps->max_compute_shared_bytes = caps->max_compute_storage_blocks = caps->max_compute_image_uniforms = 0;
        caps->vertex_capture_described = !caps->vertex_capture;
    }
    if (has_facts) {
        const std::string report = class_report(facts, cls);
        if (report.find("; for ") != std::string::npos) core::emit(core::Severity::Warning, "rhi", report);
    }
    if (forced) core::emit(core::Severity::Info, "rhi", "the " + backend + " device takes " + std::string(device_class_name(cls)) + " by force (DeviceDesc::device_class, JAGE_RHI_DEVICE_CLASS or the player's choice)");
    return true;
}

namespace {
std::uint64_t mix(std::uint64_t h, std::uint64_t v) noexcept { return core::hash_combine(h, v); }
std::uint64_t blend_key(const BlendState& b) noexcept {
    return static_cast<std::uint64_t>(b.enabled) | static_cast<std::uint64_t>(b.src_color) << 1 | static_cast<std::uint64_t>(b.dst_color) << 6 | static_cast<std::uint64_t>(b.color_op) << 11 |
           static_cast<std::uint64_t>(b.src_alpha) << 14 | static_cast<std::uint64_t>(b.dst_alpha) << 19 | static_cast<std::uint64_t>(b.alpha_op) << 24 | static_cast<std::uint64_t>(b.write_mask) << 27;
}
}  // namespace

std::uint64_t shader_content_hash(const ShaderDesc& d) noexcept {
    std::uint64_t h = core::xxh64(d.code.data(), d.code.size(), 0x5ead0001u);
    h = mix(h, core::xxh64(d.entry.data(), d.entry.size()));
    h = mix(h, static_cast<std::uint64_t>(d.stage) | static_cast<std::uint64_t>(d.threadgroup[0]) << 8 | static_cast<std::uint64_t>(d.threadgroup[1]) << 24 | static_cast<std::uint64_t>(d.threadgroup[2]) << 40);
    for (const ShaderBinding& b : d.bindings) {
        h = mix(h, core::xxh64(b.name.data(), b.name.size()));
        h = mix(h, static_cast<std::uint64_t>(b.kind) | static_cast<std::uint64_t>(b.writable) << 8 | static_cast<std::uint64_t>(b.set) << 16 | static_cast<std::uint64_t>(b.slot) << 32);
        h = mix(h, b.size);
    }
    return h;
}

namespace {
std::uint64_t graphics_key(const GraphicsPipelineDesc& d, std::uint64_t vertex, std::uint64_t fragment) noexcept {
    std::uint64_t h = core::fnv1a64("graphics");
    h = mix(h, vertex);
    h = mix(h, fragment);
    for (const VertexAttribute& a : d.attributes) h = mix(h, static_cast<std::uint64_t>(a.location) | static_cast<std::uint64_t>(a.format) << 8 | static_cast<std::uint64_t>(a.offset) << 16 | static_cast<std::uint64_t>(a.buffer) << 48);
    for (const VertexBufferLayout& l : d.vertex_buffers) h = mix(h, static_cast<std::uint64_t>(l.stride) | static_cast<std::uint64_t>(l.per_instance) << 32 | static_cast<std::uint64_t>(l.constant) << 33);
    h = mix(h, static_cast<std::uint64_t>(d.topology) | static_cast<std::uint64_t>(d.raster.cull) << 8 | static_cast<std::uint64_t>(d.raster.front) << 16 | static_cast<std::uint64_t>(d.raster.wireframe) << 24);
    h = mix(h, static_cast<std::uint64_t>(d.depth.test) | static_cast<std::uint64_t>(d.depth.write) << 1 | static_cast<std::uint64_t>(d.depth.compare) << 2);
    if (d.depth.stencil.enabled) {
        const StencilState& s = d.depth.stencil;
        h = mix(h, 1ull | static_cast<std::uint64_t>(s.compare) << 1 | static_cast<std::uint64_t>(s.fail) << 5 | static_cast<std::uint64_t>(s.depth_fail) << 9 |
                   static_cast<std::uint64_t>(s.pass) << 13 | static_cast<std::uint64_t>(s.read_mask) << 17 | static_cast<std::uint64_t>(s.write_mask) << 25);
    }
    std::uint32_t bias[2];
    static_assert(sizeof(bias) == sizeof(float) * 2);
    std::memcpy(bias, &d.raster.depth_bias, sizeof bias[0]);
    std::memcpy(bias + 1, &d.raster.slope_bias, sizeof bias[1]);
    h = mix(h, static_cast<std::uint64_t>(bias[0]) | static_cast<std::uint64_t>(bias[1]) << 32);
    h = mix(h, d.color_count | static_cast<std::uint64_t>(d.depth_format) << 8 | static_cast<std::uint64_t>(d.samples) << 16 | static_cast<std::uint64_t>(d.alpha_to_coverage) << 32);
    for (std::uint32_t i = 0; i < d.color_count && i < kMaxColorTargets; ++i) h = mix(mix(h, static_cast<std::uint64_t>(d.color_formats[i])), blend_key(d.blend[i]));
    for (const std::string_view output : d.capture_outputs) h = mix(h, core::fnv1a64(output));
    return h;
}
}  // namespace

std::uint64_t pipeline_key(const GraphicsPipelineDesc& d) noexcept {
    return graphics_key(d, d.vertex != nullptr ? d.vertex->content_hash() : 0, d.fragment != nullptr ? d.fragment->content_hash() : 0);
}
std::uint64_t pipeline_key(const ComputePipelineDesc& d) noexcept {
    return mix(core::fnv1a64("compute"), d.compute != nullptr ? d.compute->content_hash() : 0);
}
std::uint64_t listed_pipeline_key(const GraphicsPipelineDesc& d) noexcept {
    return graphics_key(d, d.vertex != nullptr ? d.vertex->code_hash() : 0, d.fragment != nullptr ? d.fragment->code_hash() : 0);
}
std::uint64_t listed_pipeline_key(const ComputePipelineDesc& d) noexcept {
    return mix(core::fnv1a64("compute"), d.compute != nullptr ? d.compute->code_hash() : 0);
}

CompileRetry compile_retry(std::string_view error, bool pipeline, bool gpu_validation) noexcept {
    if (error.find("XPC_ERROR_CONNECTION_INTERRUPTED") == std::string_view::npos) return CompileRetry::None;
    if (!pipeline) return CompileRetry::Same;
    return gpu_validation ? CompileRetry::WithoutValidation : CompileRetry::WithoutArchives;
}

DeviceBase::DeviceBase(const DeviceDesc& desc) : validation_(desc.validation), frames_in_flight_(std::max(1u, desc.frames_in_flight)), name_(desc.name), pipeline_cache_dir_(desc.pipeline_cache_directory), desc_(desc) {
    desc_.name = name_;
    desc_.pipeline_cache_directory = pipeline_cache_dir_;  // the owned copy: the caller's string may not outlive the device
    proven_file_ = std::string(desc.proven_pipelines);
    desc_.proven_pipelines = proven_file_;
}

bool DeviceBase::proven(const GraphicsPipelineDesc& desc) {
    if (proven_file_.empty()) return false;
    std::call_once(proven_read_, [&] {
        shaders::MadePipelines made{std::string(backend_name(capabilities().backend)), {}};
        std::string why;
        if (shaders::read_made_pipelines(proven_file_, made, &why)) proven_ = std::move(made.hashes);
        else core::emit(core::Severity::Warning, "rhi", "the proven pipelines " + proven_file_ + " are not used, " + why + ": the driver makes every pipeline");
    });
    const std::uint64_t hash = proven_.empty() ? 0 : graphics_record_hash(desc);
    return hash != 0 && proven_.contains(hash);
}

bool DeviceBase::without_driver(const GraphicsPipelineDesc& desc, CompiledObject& counted, bool& listed) {
    if (proven(desc)) return true;
    if (!desc.listed_only) return false;
    listed = true;
    counted.only_listed();
    return true;
}

std::string pipeline_cache_root() {
    std::string root;
    return platform::get_env("JAGE_PIPELINE_CACHE", root) && !root.empty() ? root : platform::join(platform::engine_cache_directory(), "pipelines");
}

std::string DeviceBase::pipeline_cache_folder(std::string_view backend) const {
    return pipeline_cache_dir_.empty() ? platform::join(pipeline_cache_root(), std::string(backend)) : pipeline_cache_dir_;
}

std::uint32_t DeviceBase::add_loaded_archive(std::string_view file_name, std::size_t keys) {
    std::lock_guard lock(archive_use_mutex_);
    loaded_archive_paths_.push_back(platform::join(cache_dir_, file_name));
    cache_stats_.archives.fetch_add(1, std::memory_order_relaxed);
    cache_stats_.keys.fetch_add(static_cast<std::uint32_t>(keys), std::memory_order_relaxed);
    return static_cast<std::uint32_t>(loaded_archive_paths_.size() - 1);
}

void DeviceBase::count_pipeline_hit(std::uint64_t key, std::uint32_t archive) {
    std::lock_guard lock(archive_use_mutex_);
    if (hit_keys_.insert(key).second) cache_stats_.hits.fetch_add(1, std::memory_order_relaxed);
    if (archive < loaded_archive_paths_.size()) used_archives_.insert(archive);
}

void DeviceBase::touch_used_archives() {
    std::vector<std::string> used;
    {
        std::lock_guard lock(archive_use_mutex_);
        for (const std::uint32_t i : used_archives_) used.push_back(loaded_archive_paths_[i]);
        used_archives_.clear();
    }
    touch_pipeline_archives(used);
}

MemoryTotals DeviceBase::memory_totals() const noexcept {
    MemoryTotals t;
    t.texture_bytes = memory_.texture_bytes.load(std::memory_order_relaxed);
    t.buffer_bytes = memory_.buffer_bytes.load(std::memory_order_relaxed);
    t.deferred_bytes = memory_.deferred_bytes.load(std::memory_order_relaxed);
    t.textures = memory_.textures.load(std::memory_order_relaxed);
    t.buffers = memory_.buffers.load(std::memory_order_relaxed);
    return t;
}

std::vector<MemoryUse> DeviceBase::memory_by_name() const {
    struct Key {
        std::string name;
        bool deferred = false;
        MemoryUse::Kind kind = MemoryUse::Kind::Texture;
        bool operator<(const Key& o) const noexcept {
            if (name != o.name) return name < o.name;
            if (deferred != o.deferred) return deferred < o.deferred;
            return static_cast<std::uint8_t>(kind) < static_cast<std::uint8_t>(o.kind);
        }
    };
    std::map<Key, MemoryUse> by;
    auto visit = [](void* ctx, const MemoryResourceEntry& e) {
        auto& map = *static_cast<std::map<Key, MemoryUse>*>(ctx);
        Key key{e.name.empty() ? std::string("(unnamed)") : std::string(e.name), e.deferred, e.kind};
        MemoryUse& u = map[key];
        u.bytes += e.bytes;
        u.transient_reserved += e.transient_reserved;
        if (e.transient_reserved != 0) u.transient_committed += e.bytes;
        ++u.count;
    };
    each_memory_resource(visit, &by);
    std::vector<MemoryUse> out;
    out.reserve(by.size());
    for (auto& [key, u] : by) {
        u.name = key.name;
        u.deferred = key.deferred;
        u.kind = key.kind;
        out.push_back(std::move(u));
    }
    std::sort(out.begin(), out.end(), [](const MemoryUse& a, const MemoryUse& b) {
        if (a.bytes != b.bytes) return a.bytes > b.bytes;
        if (a.name != b.name) return a.name < b.name;
        if (a.kind != b.kind) return static_cast<std::uint8_t>(a.kind) < static_cast<std::uint8_t>(b.kind);
        return a.deferred < b.deferred;
    });
    return out;
}

PipelineCacheStats DeviceBase::pipeline_cache_stats() const noexcept {
    const auto r = [](const std::atomic<std::uint32_t>& v) { return v.load(std::memory_order_relaxed); };
    return PipelineCacheStats{r(cache_stats_.archives), r(cache_stats_.ignored), r(cache_stats_.keys), r(cache_stats_.hits), r(cache_stats_.misses), r(cache_stats_.stored), r(cache_stats_.evicted)};
}

std::vector<MemoryUse> merge_kinds(std::vector<MemoryUse> uses) {
    std::vector<MemoryUse> out;
    for (MemoryUse& u : uses) {
        const auto same = std::find_if(out.begin(), out.end(), [&](const MemoryUse& o) { return o.name == u.name && o.deferred == u.deferred; });
        if (same == out.end()) { u.kind = MemoryUse::Kind::Buffer; out.push_back(std::move(u)); continue; }
        same->bytes += u.bytes;
        same->count += u.count;
        same->transient_reserved += u.transient_reserved;
        same->transient_committed += u.transient_committed;
    }
    std::stable_sort(out.begin(), out.end(), [](const MemoryUse& a, const MemoryUse& b) { return a.bytes != b.bytes ? a.bytes > b.bytes : a.name < b.name; });
    return out;
}

core::MemoryDeviceSource make_memory_device_source(Device* device, std::string_view source, core::DeviceMemoryModel memory_model, std::uint64_t counter_id) {
    return core::MemoryDeviceSource(
        source,
        [](void* user) noexcept -> std::uint64_t { return static_cast<const Device*>(user)->allocated_bytes(); },
        [](void* user, std::vector<core::MemoryRow>& out) {
            for (const MemoryUse& u : static_cast<const Device*>(user)->memory_by_name())
                out.push_back(core::MemoryRow{u.name, "rhi", "graphics device resource", core::MemoryKind::Device, u.bytes, u.count, u.deferred, u.transient_reserved, u.kind == MemoryUse::Kind::Texture});
        },
        device,
        memory_model,
        counter_id);
}

bool DeviceBase::fail(std::string_view what) const {
    core::emit(core::Severity::Error, "rhi", what);
    return false;
}

std::vector<std::uint32_t> size_descriptor_arrays(std::span<const std::uint32_t> words, std::uint32_t set, std::span<const std::pair<std::uint32_t, std::uint32_t>> counts,
                                                  std::string& error) {
    constexpr std::uint32_t kOpExtension = 10, kOpCapability = 17, kOpTypeInt = 21, kOpTypeArray = 28, kOpTypeRuntimeArray = 29, kOpTypePointer = 32, kOpConstant = 43, kOpVariable = 59, kOpDecorate = 71;
    constexpr std::uint32_t kBinding = 33, kDescriptorSet = 34, kRuntimeDescriptorArray = 5302;
    const auto bad = [&](const char* why) { error = why; return std::vector<std::uint32_t>{}; };
    if (words.size() < 5 || words[0] != 0x07230203u) return bad("the code is no SPIR-V module");
    struct Ins { std::size_t at; std::uint32_t count, op; };
    std::vector<Ins> ins;
    for (std::size_t at = 5; at < words.size();) {
        const std::uint32_t count = words[at] >> 16;
        if (count == 0 || at + count > words.size()) return bad("the SPIR-V module is cut short");
        ins.push_back({at, count, words[at] & 0xFFFFu});
        at += count;
    }
    std::unordered_map<std::uint32_t, std::uint32_t> in_set, binding_of, pointee, variable_type, sized;  // by id
    std::unordered_set<std::uint32_t> runtime;
    std::uint32_t uint_type = 0;
    bool other_indexing = false;
    for (const Ins& i : ins) {
        const std::uint32_t* w = words.data() + i.at;
        if (i.op == kOpDecorate && i.count >= 4 && w[2] == kDescriptorSet) in_set[w[1]] = w[3];
        else if (i.op == kOpDecorate && i.count >= 4 && w[2] == kBinding) binding_of[w[1]] = w[3];
        else if (i.op == kOpTypeRuntimeArray && i.count == 3) runtime.insert(w[1]);
        else if (i.op == kOpTypePointer && i.count == 4) pointee[w[1]] = w[3];
        else if (i.op == kOpVariable && i.count >= 4) variable_type[w[2]] = w[1];
        else if (i.op == kOpTypeInt && i.count == 4 && w[2] == 32 && w[3] == 0 && uint_type == 0) uint_type = w[1];
        else if (i.op == kOpCapability && i.count == 2 && w[1] >= 5301 && w[1] <= 5312 && w[1] != kRuntimeDescriptorArray) other_indexing = true;
    }
    for (const auto& [id, type] : variable_type) {
        const auto s = in_set.find(id);
        const auto p = pointee.find(type);
        if (p == pointee.end() || !runtime.contains(p->second)) continue;
        if (s == in_set.end() || s->second != set) return bad("the module declares a runtime descriptor array outside the tables' set");
        const auto b = binding_of.find(id);
        std::uint32_t count = 0;
        for (const auto& [binding, n] : counts) if (b != binding_of.end() && binding == b->second) count = n;
        if (count == 0) return bad("a descriptor array of the module sits at a binding the device has no table for");
        const auto [it, fresh] = sized.emplace(p->second, count);
        if (!fresh && it->second != count) return bad("one array type of the module serves two bindings of different sizes");
    }
    // a module that names the capability without such an array only loses the capability
    bool types_begun = sized.empty();
    std::uint32_t bound = words[3];
    if (uint_type == 0 && !sized.empty()) uint_type = bound++;
    std::unordered_map<std::uint32_t, std::uint32_t> constant;  // by size
    for (const auto& [id, n] : sized) if (!constant.contains(n)) constant[n] = bound++;
    std::vector<std::uint32_t> out(words.begin(), words.begin() + 5);
    out.reserve(words.size() + 32);
    for (const Ins& i : ins) {
        const std::uint32_t* w = words.data() + i.at;
        if (i.op == kOpCapability && w[1] == kRuntimeDescriptorArray) continue;
        // the extension goes with its last capability
        if (i.op == kOpExtension && !other_indexing && std::strncmp(reinterpret_cast<const char*>(w + 1), "SPV_EXT_descriptor_indexing", (i.count - 1) * 4) == 0) continue;
        if (!types_begun && ((i.op >= 19 && i.op <= 39) || (i.op >= 41 && i.op <= 52) || i.op == kOpVariable)) {
            // the array sizes are constants of the 32-bit unsigned type, which moves ahead of every type that needs one
            types_begun = true;
            out.insert(out.end(), {(4u << 16) | kOpTypeInt, uint_type, 32u, 0u});
            for (const auto& [n, id] : constant) out.insert(out.end(), {(4u << 16) | kOpConstant, uint_type, id, n});
        }
        if (i.op == kOpTypeInt && w[1] == uint_type && !sized.empty()) continue;
        if (const auto s = i.op == kOpTypeRuntimeArray ? sized.find(w[1]) : sized.end(); s != sized.end()) {
            out.insert(out.end(), {(4u << 16) | kOpTypeArray, w[1], w[2], constant[s->second]});
            continue;
        }
        out.insert(out.end(), w, w + i.count);
    }
    if (!types_begun) return bad("the SPIR-V module declares no type");
    out[3] = bound;
    return out;
}

void BindlessTable::reset(std::uint32_t capacity, std::uint32_t global, void* memory, std::uint32_t window_private, std::uint32_t window_handles, std::uint32_t window_first) {
    std::lock_guard lock(mutex_);
    capacity_ = capacity;
    stride_ = std::max(1u, window_handles);
    first_ = std::min(window_first, capacity);
    global_ = first_ > 0 ? first_ : std::min({global, capacity, kBindlessWindowHandles - 1});
    window_private_ = window_private;
    global_next_ = 0;
    memory_ = memory;
    global_free_.clear();
    const std::uint32_t n = windows();
    window_next_.assign(n, 0);
    window_free_.assign(n, {});
    window_kind_.assign(n, kWindowEmpty);
    window_live_.assign(n, 0);
    for (std::uint32_t w = 0; w < n; ++w) window_next_[w] = window_base(w) + (slots() ? 0u : global_);
    owner_.assign(capacity, kInvalidBindless);
    aliases_.assign(capacity, {});
    rebound_.assign(capacity, 0);
    generation_.fetch_add(1, std::memory_order_acq_rel);
}
std::uint32_t BindlessTable::windows() const noexcept {
    if (slots()) return (capacity_ - first_) / stride_;
    return (capacity_ + stride_ - 1) / stride_;
}
std::uint32_t BindlessTable::window_of(std::uint32_t index) const noexcept { return index < first_ ? kBindlessGlobalWindow : (index - first_) / stride_; }
std::uint32_t BindlessTable::take_global() {
    if (!global_free_.empty()) { const std::uint32_t i = global_free_.back(); global_free_.pop_back(); return i; }
    return global_next_ < global_ ? global_next_++ : kInvalidBindless;
}
std::uint32_t BindlessTable::window_end(std::uint32_t w) const noexcept {
    const std::uint64_t private_end = std::uint64_t{window_base(w)} + (slots() ? 0u : global_) + window_private_;
    return static_cast<std::uint32_t>(std::min<std::uint64_t>({capacity_, std::uint64_t{window_base(w)} + stride_, private_end}));
}
std::uint32_t BindlessTable::take_window(std::uint32_t w) {
    if (w >= window_next_.size()) return kInvalidBindless;
    std::uint32_t i = kInvalidBindless;
    if (!window_free_[w].empty()) { i = window_free_[w].back(); window_free_[w].pop_back(); }
    else if (const std::uint32_t end = window_end(w); window_next_[w] < end) i = window_next_[w]++;
    if (i != kInvalidBindless) ++window_live_[w];
    return i;
}
// texture slots: a primary goes to a pool window with room, else the highest empty window becomes one
std::uint32_t BindlessTable::take_pool() {
    for (std::uint32_t w = static_cast<std::uint32_t>(window_kind_.size()); w-- > 0;)
        if (window_kind_[w] == kWindowPool) if (const std::uint32_t i = take_window(w); i != kInvalidBindless) return i;
    for (std::uint32_t w = static_cast<std::uint32_t>(window_kind_.size()); w-- > 0;) {
        if (window_kind_[w] != kWindowEmpty || window_live_[w] != 0) continue;
        window_kind_[w] = kWindowPool;
        return take_window(w);
    }
    return kInvalidBindless;
}
void BindlessTable::put(std::uint32_t index) {
    owner_[index] = kInvalidBindless;
    rebound_[index] = 0;
    if (freed_set_ && !slots() && memory_ != nullptr) store(index, freed_);
    if (index < global_) { global_free_.push_back(index); return; }
    const std::uint32_t w = slots() ? window_of(index) : index / stride_;
    window_free_[w].push_back(index);
    if (window_live_[w] > 0 && --window_live_[w] == 0 && slots()) window_kind_[w] = kWindowEmpty;
    if (slots() && memory_ != nullptr) std::memset(static_cast<std::uint8_t*>(memory_) + static_cast<std::size_t>(index) * 8, 0, 8);  // a freed slot entry names nothing
}
void BindlessTable::store(std::uint32_t index, const void* entry8) {
    auto* base = static_cast<std::uint8_t*>(memory_);
    std::memcpy(base + static_cast<std::size_t>(index) * 8, entry8, 8);
    if (index < global_ && !slots())  // a global entry is mirrored into every window
        for (std::uint32_t w = 1; w < window_next_.size(); ++w)
            if (index + w * stride_ < capacity_) std::memcpy(base + static_cast<std::size_t>(index + w * stride_) * 8, entry8, 8);
}
void BindlessTable::freed_entry(const void* entry8) {
    std::lock_guard lock(mutex_);
    std::memcpy(freed_, entry8, 8);
    freed_set_ = true;
}
void BindlessTable::copy_entry(std::uint32_t from, std::uint32_t to) {
    if (memory_ == nullptr) return;
    auto* base = static_cast<std::uint8_t*>(memory_);
    std::memmove(base + static_cast<std::size_t>(to) * 8, base + static_cast<std::size_t>(from) * 8, 8);
    if (to < global_ && !slots())  // a global entry is mirrored into every window
        for (std::uint32_t w = 1; w < window_next_.size(); ++w)
            if (to + w * stride_ < capacity_) std::memmove(base + static_cast<std::size_t>(to + w * stride_) * 8, base + static_cast<std::size_t>(from) * 8, 8);
}
std::uint32_t BindlessTable::allocate(BindlessResidency residency) {
    std::lock_guard lock(mutex_);
    std::uint32_t i = kInvalidBindless;
    if (residency == BindlessResidency::Global) i = take_global();
    if (slots()) {
        if (residency == BindlessResidency::Window) i = take_pool();
    } else {
        for (std::uint32_t w = 0; i == kInvalidBindless && w < window_next_.size(); ++w) {
            i = take_window(w);
            if (residency == BindlessResidency::Global) break;  // a full global range spills into window 0 only
        }
        if (i == kInvalidBindless && global_ == capacity_) i = take_global();  // a table that is all global has no window part
    }
    if (i != kInvalidBindless) owner_[i] = i;
    generation_.fetch_add(1, std::memory_order_acq_rel);
    return i;
}
std::uint32_t BindlessTable::share(std::uint32_t index, BindlessResidency residency) {
    {
        const std::lock_guard lock(mutex_);
        if (slots() || index >= capacity_ || owner_[index] == kInvalidBindless) return kInvalidBindless;
    }
    const std::uint32_t i = allocate(residency);
    if (i == kInvalidBindless) return i;
    const std::lock_guard lock(mutex_);
    copy_entry(index, i);
    generation_.fetch_add(1, std::memory_order_acq_rel);
    return i;
}
bool BindlessTable::read(std::uint32_t index, void* entry8) const {
    std::lock_guard lock(mutex_);
    if (memory_ == nullptr || index >= capacity_) return false;
    std::memcpy(entry8, static_cast<const std::uint8_t*>(memory_) + static_cast<std::size_t>(index) * 8, 8);
    return true;
}
void BindlessTable::write(std::uint32_t index, const void* entry8) {
    std::lock_guard lock(mutex_);
    if (memory_ == nullptr || index >= capacity_) return;
    store(index, entry8);
    for (const std::uint32_t a : aliases_[index]) copy_entry(index, a);  // a rewritten primary refreshes its aliases
    generation_.fetch_add(1, std::memory_order_acq_rel);
}
std::uint32_t BindlessTable::alias(std::uint32_t index, std::uint32_t window) {
    std::lock_guard lock(mutex_);
    if (index >= capacity_ || owner_[index] == kInvalidBindless) return kInvalidBindless;
    const std::uint32_t primary = owner_[index];
    const auto in_window = [&](std::uint32_t i) { return slots() ? window_of(i) == window : i / stride_ == window; };
    // a slots window mirrors no global entry, so a global texture takes an alias of its own there
    auto serves = [&](std::uint32_t i) { return window == kBindlessGlobalWindow ? i < global_ : ((i < global_ && !slots()) || in_window(i)); };
    // a rebind target's own primary is freed with that texture: its holders get the moved indices or a new alias
    if (serves(index) && (index != primary || !rebound_[primary])) return index;
    if (serves(primary) && !rebound_[primary]) return primary;
    for (const std::uint32_t a : aliases_[primary]) if (serves(a)) return a;
    return make_alias(primary, window);
}
std::uint32_t BindlessTable::alias_again(std::uint32_t index, std::uint32_t window) {
    std::lock_guard lock(mutex_);
    if (index >= capacity_ || owner_[index] == kInvalidBindless) return kInvalidBindless;
    return make_alias(owner_[index], window);
}
std::uint32_t BindlessTable::make_alias(std::uint32_t primary, std::uint32_t window) {
    if (slots() && window != kBindlessGlobalWindow && (window >= window_kind_.size() || window_kind_[window] == kWindowPool)) return kInvalidBindless;
    const std::uint32_t a = window == kBindlessGlobalWindow ? take_global() : take_window(window);
    if (a == kInvalidBindless) return kInvalidBindless;
    if (slots() && window != kBindlessGlobalWindow) window_kind_[window] = kWindowAliases;
    owner_[a] = primary;
    aliases_[primary].push_back(a);
    copy_entry(primary, a);
    generation_.fetch_add(1, std::memory_order_acq_rel);
    return a;
}
void BindlessTable::drop_alias(std::uint32_t a) {
    const std::uint32_t primary = owner_[a];
    if (primary == kInvalidBindless || primary == a) return;
    std::erase(aliases_[primary], a);
    put(a);
}
void BindlessTable::unalias(std::uint32_t alias) {
    std::lock_guard lock(mutex_);
    if (alias >= capacity_) return;
    drop_alias(alias);
    generation_.fetch_add(1, std::memory_order_acq_rel);
}
void BindlessTable::release_window(std::uint32_t window) {
    std::lock_guard lock(mutex_);
    if (window >= window_next_.size()) return;
    const std::uint32_t lo = window_base(window), hi = window_end(window);
    for (std::uint32_t i = lo; i < hi && i < capacity_; ++i) if (i >= global_) drop_alias(i);
    generation_.fetch_add(1, std::memory_order_acq_rel);
}
void BindlessTable::global_aliases(std::uint32_t primary, std::vector<std::uint32_t>& out) const {
    std::lock_guard lock(mutex_);
    if (primary >= capacity_ || owner_[primary] != primary) return;
    for (const std::uint32_t a : aliases_[primary]) if (a < global_) out.push_back(a);
}
bool BindlessTable::rebind(std::uint32_t index, std::uint32_t to) {
    std::lock_guard lock(mutex_);
    if (index >= capacity_ || to >= capacity_ || owner_[index] == kInvalidBindless || owner_[to] != to) return false;
    const std::uint32_t from = owner_[index];
    if (from == to) return true;
    std::vector<std::uint32_t> moved = std::move(aliases_[from]);
    aliases_[from].clear();
    // the primary the caller holds moves with it; an alias holder leaves the old primary to its texture's release
    if (index == from) moved.push_back(from);
    for (const std::uint32_t a : moved) {
        owner_[a] = to;
        aliases_[to].push_back(a);
        copy_entry(to, a);
    }
    rebound_[to] = 1;
    generation_.fetch_add(1, std::memory_order_acq_rel);
    return true;
}
void BindlessTable::release_owned(std::uint32_t primary) {
    for (const std::uint32_t a : aliases_[primary]) put(a);
    aliases_[primary].clear();
    put(primary);
    generation_.fetch_add(1, std::memory_order_acq_rel);
}
std::uint32_t BindlessTable::free_in(std::uint32_t window) const {
    std::lock_guard lock(mutex_);
    if (window == kBindlessGlobalWindow) return static_cast<std::uint32_t>(global_free_.size()) + (global_ - global_next_);
    if (window >= window_next_.size()) return 0;
    if (slots() && window_kind_[window] == kWindowPool) return 0;  // primaries only: no holder places textures there
    const std::uint32_t end = window_end(window);
    return static_cast<std::uint32_t>(window_free_[window].size()) + (end - std::min(end, window_next_[window]));
}

namespace {
// the texture slots tables of a GL program: never in a D3D12 root signature or among the parameter textures
bool is_slot_table_binding(std::string_view name) noexcept {
    if (name == "JageSlotMap" || name == "JageRecordMap" || name == "gSlots2D" || name == "gSlotsCube" || name == "gSlotsArray" || name == "gSlots3D" || name == "gRecords") return true;
    // WGSL's units of their own: gSlots2D0 to gSlots3D13 and their samplers gSlots2D0S to gSlots3D13S
    for (const std::string_view array : {std::string_view("gSlots2D"), std::string_view("gSlotsCube"), std::string_view("gSlotsArray"), std::string_view("gSlots3D")}) {
        if (!name.starts_with(array)) continue;
        std::string_view digits = name.substr(array.size());
        if (digits.ends_with('S')) digits.remove_suffix(1);
        if (!digits.empty() && digits.size() <= 2 && std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) return true;
    }
    return false;
}
}  // namespace

bool is_engine_binding(std::string_view name) noexcept {
    return name == "gPush" || name == "gTextures" || name == "gTexturesCube" || name == "gTexturesArray" || name == "gTextures3D" || name == "gTexturesMS" || name == "gSamplers" || name == "gBuffers" ||
           is_slot_table_binding(name);
}

std::uint32_t parameter_buffer_count(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b) noexcept {
    std::uint32_t n = 0;
    auto counted = [](const ShaderBinding& s) { return !is_engine_binding(s.name) && (s.kind == BindingKind::ConstantBuffer || s.kind == BindingKind::StorageBuffer); };
    for (const ShaderBinding& s : a) if (counted(s)) ++n;
    for (const ShaderBinding& s : b) {
        if (!counted(s)) continue;
        const bool shared = std::any_of(a.begin(), a.end(), [&](const ShaderBinding& o) { return o.name == s.name && counted(o); });
        if (!shared) ++n;
    }
    return n;
}

std::vector<DeclaredParameterBuffer> declared_parameter_buffers(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b) {
    std::vector<DeclaredParameterBuffer> out;
    for (const std::span<const ShaderBinding> list : {a, b}) {
        for (const ShaderBinding& s : list) {
            if (s.set != 0 || is_engine_binding(s.name)) continue;
            if (s.kind != BindingKind::ConstantBuffer && s.kind != BindingKind::StorageBuffer) continue;
            const bool seen = std::any_of(out.begin(), out.end(), [&](const DeclaredParameterBuffer& d) { return d.kind == s.kind && d.slot == s.slot; });
            if (!seen) out.push_back(DeclaredParameterBuffer{s.kind, s.slot, std::string(s.name)});
        }
    }
    return out;
}

std::string ParameterBufferTracker::unset_error(std::string_view call, std::string_view pipeline_name,
                                                std::span<const DeclaredParameterBuffer> declared) const {
    std::string missing;
    for (const DeclaredParameterBuffer& d : declared) {
        if (has(d.kind, d.slot)) continue;
        if (!missing.empty()) missing.append(", ");
        missing.append(d.name.empty() ? std::string("<unnamed>") : d.name);
        missing.append(" (slot ").append(std::to_string(d.slot)).append(")");
    }
    if (missing.empty()) return {};
    const std::string pipe = pipeline_name.empty() ? std::string("a pipeline") : "pipeline " + std::string(pipeline_name);
    return std::string(call) + ": " + pipe + " declares buffer parameter(s) never set: " + missing;
}

std::uint32_t push_block_bytes(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b) noexcept {
    std::uint32_t bytes = 0;
    for (const std::span<const ShaderBinding> list : {a, b})
        for (const ShaderBinding& s : list) if (s.name == "gPush" || s.kind == BindingKind::PushConstants) bytes = std::max(bytes, s.size);
    return bytes;
}
std::string short_push_message(std::size_t pushed, std::uint32_t block) {
    return std::string(core::kShortPushPrefix) + std::to_string(pushed) + " bytes do not cover the pipeline's push block of " + std::to_string(block) + " bytes (the CPU struct and the shader's block differ)";
}

// D3D12's root signature over both stages as the D3D12 backend builds it: the push block, two DWORDs a buffer or table view, one a texture
std::uint32_t root_signature_dwords(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b) noexcept {
    std::uint32_t push = 0, dwords = 0;
    const auto cost = [&](const ShaderBinding& s) -> std::uint32_t {
        if (s.name == "gPush" || s.kind == BindingKind::PushConstants) { push = std::max(push, std::max(1u, (std::min(s.size, kMaxPushConstantBytes) + 3u) / 4u)); return 0; }
        if (s.kind == BindingKind::ConstantBuffer || s.kind == BindingKind::StorageBuffer) return 2;
        return s.kind == BindingKind::Texture || s.kind == BindingKind::StorageTexture ? 1u : 0u;
    };
    for (const ShaderBinding& s : a) if (!is_slot_table_binding(s.name)) dwords += cost(s);
    for (const ShaderBinding& s : b) if (!is_slot_table_binding(s.name) && std::none_of(a.begin(), a.end(), [&](const ShaderBinding& o) { return o.name == s.name && o.slot == s.slot; })) dwords += cost(s);
    return dwords + push;
}

bool DeviceBase::check_parameter_buffers(std::span<const ShaderBinding> a, std::span<const ShaderBinding> b, std::string_view what) const {
    const std::uint32_t n = parameter_buffer_count(a, b);
    if (n > kMaxParameterBuffers) return fail(std::string(what) + ": " + std::to_string(n) + " parameter-block buffers, the engine allows " + std::to_string(kMaxParameterBuffers) + " on every platform");
    // parameter textures: each name once over both stages, storage textures per stage
    std::uint32_t textures = 0, storage_a = 0, storage_b = 0;
    for (const ShaderBinding& x : a) {
        if (is_slot_table_binding(x.name)) continue;
        if (x.kind == BindingKind::Texture || x.kind == BindingKind::StorageTexture) ++textures;
        if (x.kind == BindingKind::StorageTexture) ++storage_a;
    }
    for (const ShaderBinding& x : b) {
        if (is_slot_table_binding(x.name) || (x.kind != BindingKind::Texture && x.kind != BindingKind::StorageTexture)) continue;
        if (x.kind == BindingKind::StorageTexture) ++storage_b;
        if (std::none_of(a.begin(), a.end(), [&](const ShaderBinding& y) { return y.name == x.name; })) ++textures;
    }
    if (const std::uint32_t dwords = root_signature_dwords(a, b); dwords > shaders::kRootSignatureDwords)
        return fail(std::string(what) + ": its stages need " + std::to_string(dwords) + " root signature DWORDs together, D3D12 allows " + std::to_string(shaders::kRootSignatureDwords) + " (the engine holds it on every platform)");
    if (textures > kMaxParameterTextures || storage_a > kMaxStorageTextures || storage_b > kMaxStorageTextures)
        return fail(std::string(what) + ": " + std::to_string(textures) + " parameter textures, " + std::to_string(std::max(storage_a, storage_b)) + " storage textures in a stage; the engine allows " + std::to_string(kMaxParameterTextures) + " and " + std::to_string(kMaxStorageTextures) + " on every platform (manual 08, \"Storage textures\")");
    return true;
}

#if !defined(JAGE_RHI_GLES)
namespace gles {
bool binding_counts(const Device&, std::uint64_t, BindingCounts&, std::vector<PassBindingCounts>*) { return false; }
bool frame_binding_counts(const Device&, std::uint64_t, BindingCounts&, std::vector<PassBindingCounts>*) { return false; }
std::string indexed_form_failure(const Device&) { return {}; }
}  // namespace gles
#endif

namespace {
constexpr std::uint32_t kDeferUnalias = 0xFFFFFFF0u, kDeferWindowRelease = 0xFFFFFFF1u;  // Deferred::Backend handle indices of the table's own
}
void DeviceBase::bindless_unalias(std::uint32_t alias) { if (texture_table_ != nullptr) defer(Deferred{Deferred::Backend, Handle{kDeferUnalias, 0}, alias}); }
void DeviceBase::bindless_window_release(std::uint32_t window) { if (texture_table_ != nullptr) defer(Deferred{Deferred::Backend, Handle{kDeferWindowRelease, 0}, window}); }
void DeviceBase::release_one(const Deferred& d) {
    if (d.kind == Deferred::Backend && texture_table_ != nullptr && d.handle.index == kDeferUnalias) { texture_table_->unalias(static_cast<std::uint32_t>(d.backend_token)); return; }
    if (d.kind == Deferred::Backend && texture_table_ != nullptr && d.handle.index == kDeferWindowRelease) { texture_table_->release_window(static_cast<std::uint32_t>(d.backend_token)); return; }
    release_deferred(d);
}

void DeviceBase::defer(Deferred d) {
    std::lock_guard lock(frame_mutex_);
    pending_.push_back(d);
    ++stats_.deferred_destroys;
}

void DeviceBase::begin_frame() {
    JAGE_PROFILE_ZONE("begin_frame", "rhi");
    in_frame_.store(false, std::memory_order_relaxed);
    reclaim_uploads();
    std::vector<Deferred> release;
    std::uint32_t pacing = 0;
    {
        std::lock_guard lock(frame_mutex_);
        release.swap(release_scratch_);
        // release every frame whose fences completed; the oldest frame beyond frames_in_flight is waited for
        std::size_t released = 0;
        for (; released < frames_.size(); ++released) {
            FrameRecord& f = frames_[released];
            bool done = true;
            for (int q = 0; q < static_cast<int>(QueueType::Count); ++q) if (completed_value(static_cast<QueueType>(q)) < f.fence[q]) done = false;
            if (!done) {
                if (frames_.size() - released < frames_in_flight_) break;
                ++pacing;
                for (int q = 0; q < static_cast<int>(QueueType::Count); ++q) if (completed_value(static_cast<QueueType>(q)) < f.fence[q]) wait(static_cast<QueueType>(q), f.fence[q]);
            }
            release.insert(release.end(), f.deferred.begin(), f.deferred.end());
            f.deferred.clear();
            spare_deferred_.push_back(std::move(f.deferred));
        }
        frames_.erase(frames_.begin(), frames_.begin() + static_cast<std::ptrdiff_t>(released));
        stats_.frame = frame_.load(std::memory_order_acquire);
        stats_.command_lists = stats_.draws = stats_.dispatches = 0;
        pipeline_misses_.store(0, std::memory_order_relaxed);
        pipeline_archive_lookups_.store(0, std::memory_order_relaxed);
        stats_.render_encoders = stats_.compute_encoders = stats_.blit_encoders = 0;
        gpu_waits_.store(0, std::memory_order_relaxed);
        pacing_waits_.store(pacing, std::memory_order_relaxed);
        frame_creates_.store(0, std::memory_order_relaxed);
        frame_buffers_created_.store(0, std::memory_order_relaxed);
        ui_upload_bytes_.store(0, std::memory_order_relaxed);
        ui_image_copy_bytes_.store(0, std::memory_order_relaxed);
        ui_image_copies_.store(0, std::memory_order_relaxed);
        ui_image_deferred_.store(0, std::memory_order_relaxed);
        ui_image_skipped_.store(0, std::memory_order_relaxed);
        frame_thread_.store(platform::current_thread_id(), std::memory_order_relaxed);
        joined_thread_.store(0, std::memory_order_relaxed);
        frame_gpu_span_latched_.store(frame_gpu_span_consumers_.load(std::memory_order_relaxed) > 0 || core::profiler_consumers() != 0, std::memory_order_release);
        in_frame_.store(true, std::memory_order_relaxed);
    }
    for (const Deferred& d : release) release_one(d);
    release.clear();
    std::lock_guard lock(frame_mutex_);
    release_scratch_.swap(release);
}

void DeviceBase::keep_ahead(PipelineHandle h) {
    if (const std::uint64_t key = made_key(h); key != 0) {
        std::lock_guard lock(ahead_mutex_);
        ahead_.emplace(key, h);
        ahead_count_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (alive(h)) destroy(h);
}

namespace {
// a shader's identity without its code: what a create_shader of the same pack entry passes again
std::string ahead_shader_key(const ShaderDesc& d) {
    std::string k = pipeline_key_hex(d.code_hash) + " " + std::to_string(static_cast<unsigned>(d.stage));
    for (const std::uint32_t t : d.threadgroup) k += " " + std::to_string(t);
    k += " ";
    k += d.entry;
    for (const ShaderBinding& b : d.bindings) {
        k += "|";
        k += b.name;
        k += " " + std::to_string(static_cast<unsigned>(b.kind)) + " " + std::to_string(b.set) + " " + std::to_string(b.slot) + " " + std::to_string(b.size) + (b.writable ? " w" : "");
    }
    return k;
}
}  // namespace

void DeviceBase::keep_ahead(const ShaderDesc& desc, std::unique_ptr<ShaderObject> shader) {
    if (shader == nullptr || desc.code_hash == 0) return;
    std::lock_guard lock(ahead_mutex_);
    if (ahead_shaders_.try_emplace(ahead_shader_key(desc), std::move(shader)).second) ahead_shader_count_.fetch_add(1, std::memory_order_relaxed);
}

std::unique_ptr<ShaderObject> DeviceBase::take_ahead(const ShaderDesc& desc, CompiledObject& counted) {
    if (desc.code_hash == 0 || t_no_shader_taken != 0 || ahead_shader_count_.load(std::memory_order_relaxed) == 0) return nullptr;
    std::unique_ptr<ShaderObject> s;
    {
        std::lock_guard lock(ahead_mutex_);
        const auto it = ahead_shaders_.find(ahead_shader_key(desc));
        if (it == ahead_shaders_.end()) return nullptr;
        s = std::move(it->second);
        ahead_shaders_.erase(it);
        ahead_shader_count_.fetch_sub(1, std::memory_order_relaxed);
    }
    counted.handed_over();
    return s;
}

bool DeviceBase::holds_ahead(const GraphicsPipelineDesc& desc) const noexcept {
    if (ahead_count_.load(std::memory_order_relaxed) == 0) return false;
    const std::uint64_t key = listed_pipeline_key(desc);
    const std::lock_guard lock(ahead_mutex_);
    return ahead_.contains(key);
}
bool DeviceBase::holds_ahead(const ComputePipelineDesc& desc) const noexcept {
    if (ahead_count_.load(std::memory_order_relaxed) == 0) return false;
    const std::uint64_t key = listed_pipeline_key(desc);
    const std::lock_guard lock(ahead_mutex_);
    return ahead_.contains(key);
}

PipelineHandle DeviceBase::take_ahead(std::uint64_t key, CompiledObject& counted) {
    if (key == 0 || ahead_count_.load(std::memory_order_relaxed) == 0) return {};
    PipelineHandle h;
    {
        std::lock_guard lock(ahead_mutex_);
        const auto it = ahead_.find(key);
        if (it == ahead_.end()) return {};
        h = it->second;
        ahead_.erase(it);
        ahead_count_.fetch_sub(1, std::memory_order_relaxed);
    }
    counted.handed_over();
    return h;
}

void DeviceBase::drop_ahead() {
    std::unordered_multimap<std::uint64_t, PipelineHandle> kept;
    std::unordered_map<std::string, std::unique_ptr<ShaderObject>> shaders;
    {
        std::lock_guard lock(ahead_mutex_);
        kept.swap(ahead_);
        shaders.swap(ahead_shaders_);
        ahead_count_.store(0, std::memory_order_relaxed);
        ahead_shader_count_.store(0, std::memory_order_relaxed);
    }
    shaders.clear();
    for (const auto& kept_one : kept) destroy(kept_one.second);
}

void DeviceBase::reclaim_deferred() {
    if (in_frame_.load(std::memory_order_relaxed)) return;
    reclaim_uploads();
    std::vector<Deferred> release;
    {
        std::lock_guard lock(frame_mutex_);
        if (in_frame_.load(std::memory_order_relaxed)) return;
        release.swap(release_scratch_);
        std::size_t released = 0;
        for (; released < frames_.size(); ++released) {
            FrameRecord& f = frames_[released];
            bool done = true;
            for (int q = 0; q < static_cast<int>(QueueType::Count); ++q) if (completed_value(static_cast<QueueType>(q)) < f.fence[q]) done = false;
            if (!done) break;
            release.insert(release.end(), f.deferred.begin(), f.deferred.end());
            f.deferred.clear();
            spare_deferred_.push_back(std::move(f.deferred));
        }
        frames_.erase(frames_.begin(), frames_.begin() + static_cast<std::ptrdiff_t>(released));
    }
    for (const Deferred& d : release) release_one(d);
    release.clear();
    FrameRecord between{};
    {
        std::lock_guard lock(frame_mutex_);
        release_scratch_.swap(release);
        if (!frames_.empty() || pending_.empty()) return;
        // destroyed since the last frame: it goes once what is submitted by now is done, no further frame has to come for it
        between.frame = frame_.load(std::memory_order_acquire);
        between.deferred.swap(pending_);
        if (!spare_deferred_.empty()) {
            pending_.swap(spare_deferred_.back());
            spare_deferred_.pop_back();
        }
    }
    flush_uploads();
    submitted_values(between.fence);
    std::lock_guard lock(frame_mutex_);
    frames_.push_back(std::move(between));
}

void DeviceBase::release_all_deferred() {
    std::vector<Deferred> release;
    {
        std::lock_guard lock(frame_mutex_);
        for (const FrameRecord& f : frames_) release.insert(release.end(), f.deferred.begin(), f.deferred.end());
        frames_.clear();
        release.insert(release.end(), pending_.begin(), pending_.end());
        pending_.clear();
    }
    for (const Deferred& d : release) release_one(d);
}

FrameStats DeviceBase::frame_stats() const noexcept {
    FrameStats s;
    s.frame = stats_.frame.load(std::memory_order_relaxed);
    s.command_lists = stats_.command_lists.load(std::memory_order_relaxed);
    s.draws = stats_.draws.load(std::memory_order_relaxed);
    s.dispatches = stats_.dispatches.load(std::memory_order_relaxed);
    s.render_encoders = stats_.render_encoders.load(std::memory_order_relaxed);
    s.compute_encoders = stats_.compute_encoders.load(std::memory_order_relaxed);
    s.blit_encoders = stats_.blit_encoders.load(std::memory_order_relaxed);
    s.deferred_destroys = stats_.deferred_destroys.load(std::memory_order_relaxed);
    s.pipeline_misses = pipeline_misses_.load(std::memory_order_relaxed);
    s.pipeline_archive_lookups = pipeline_archive_lookups_.load(std::memory_order_relaxed);
    s.gpu_waits = gpu_waits_.load(std::memory_order_relaxed);
    s.pacing_waits = pacing_waits_.load(std::memory_order_relaxed);
    s.creates_with_data = frame_creates_.load(std::memory_order_relaxed);
    s.buffers_created = frame_buffers_created_.load(std::memory_order_relaxed);
    s.ui_upload_bytes = ui_upload_bytes_.load(std::memory_order_relaxed);
    s.ui_image_copy_bytes = ui_image_copy_bytes_.load(std::memory_order_relaxed);
    s.ui_image_copies = ui_image_copies_.load(std::memory_order_relaxed);
    s.ui_image_copies_deferred = ui_image_deferred_.load(std::memory_order_relaxed);
    s.ui_image_repaints_skipped = ui_image_skipped_.load(std::memory_order_relaxed);
    return s;
}

UploadStats DeviceBase::upload_stats() const noexcept {
    UploadStats s;
    s.pending_bytes = uploads_.pending.load(std::memory_order_relaxed);
    s.in_flight_bytes = uploads_.in_flight.load(std::memory_order_relaxed);
    s.in_flight_peak = uploads_.peak.load(std::memory_order_relaxed);
    s.reclaimed_bytes = uploads_.reclaimed.load(std::memory_order_relaxed);
    s.dropped_bytes = uploads_.dropped.load(std::memory_order_relaxed);
    s.batches = uploads_.batches.load(std::memory_order_relaxed);
    s.cap_waits = uploads_.cap_waits.load(std::memory_order_relaxed);
    s.creates_with_data = uploads_.creates.load(std::memory_order_relaxed);
    s.clears_at_creation = uploads_.clears.load(std::memory_order_relaxed);
    s.fills = uploads_.fills.load(std::memory_order_relaxed);
    return s;
}

bool DeviceBase::check_fill(const BufferDesc* d, std::uint64_t offset, std::uint64_t size) const {
    if (!check(d != nullptr, "fill_buffer: buffer handle is not alive")) return false;
    if (!check(d->memory == MemoryKind::Device, "fill_buffer: " + std::string(d->name) + " is mapped, write it there")) return false;
    return check(size != 0 && offset % 4 == 0 && size % 4 == 0 && offset <= d->size && size <= d->size - offset, "fill_buffer: the range is empty, not of whole words or past the end of " + std::string(d->name));
}

bool DeviceBase::check_clear_at_creation(const TextureDesc* d, ResourceState after) const {
    if (!check(d != nullptr, "clear_at_creation: texture handle is not alive")) return false;
    const std::string why = clear_at_creation_refusal(*d, after);
    return check(why.empty(), "clear_at_creation: " + why);
}

void DeviceBase::count_gpu_wait() noexcept {
    const std::uint64_t self = platform::current_thread_id();
    const bool joined = joined_thread_.load(std::memory_order_relaxed) == self;
    // the joined thread's work after end_frame (the player's upload step) counts into that frame until the next begin_frame
    if (in_frame_.load(std::memory_order_relaxed) ? frame_thread_.load(std::memory_order_relaxed) == self || joined : joined) gpu_waits_.fetch_add(1, std::memory_order_relaxed);
}

namespace {
// Lets a held submit go once the wait for it was counted or is over, or after two seconds where the waits of the thread are not counted.
struct HoldRelease {
    Device* device;
    std::uint32_t counted;
    std::atomic<bool> over{false};
    static void run(void* arg) {
        const HoldRelease& r = *static_cast<const HoldRelease*>(arg);
        const std::int64_t start = platform::monotonic_ns();
        while (!r.over.load(std::memory_order_acquire) && r.device->frame_stats().gpu_waits == r.counted && platform::monotonic_ns() - start < 2'000'000'000) platform::sleep_ns(100'000);
        r.device->release_held_submit();
    }
};
}  // namespace

void inject_gpu_wait(Device& device, const std::function<void(std::uint64_t value)>& before_wait) {
    CommandList* list = device.create_command_list(QueueType::Graphics, "injected-wait");
    list->begin();
    list->end();
    CommandList* const lists[] = {list};
    const bool held = device.hold_next_submit();
    if (!held) core::emit(core::Severity::Warning, "rhi", "the injected GPU wait may find its work done: this device holds no submit");
    const std::uint64_t value = device.submit(QueueType::Graphics, lists);
    if (before_wait) before_wait(value);
    HoldRelease release{&device, device.frame_stats().gpu_waits};
    platform::ThreadHandle thread{};
    const bool started = held && platform::start_thread_with_stack(platform::ThreadKind::Work, std::size_t{256} << 10, &HoldRelease::run, &release, thread);
    if (held && !started) device.release_held_submit();
    device.wait(QueueType::Graphics, value);
    release.over.store(true, std::memory_order_release);  // a lost device ends the wait uncounted
    if (started) platform::join_thread(thread);
    device.destroy_command_list(list);
}

void DeviceBase::join_frame(std::uint64_t frame) noexcept {
    std::lock_guard lock(frame_mutex_);
    if (in_frame_.load(std::memory_order_relaxed) && frame == frame_) joined_thread_.store(platform::current_thread_id(), std::memory_order_relaxed);
}

void DeviceBase::count_create_with_data(std::string_view name) {
    uploads_.creates.fetch_add(1, std::memory_order_relaxed);
    frame_creates_.fetch_add(1, std::memory_order_relaxed);
    note_object("create with data", name.empty() ? std::string_view("(unnamed)") : name);
}

void DeviceBase::submitted_values(std::uint64_t (&out)[static_cast<int>(QueueType::Count)]) {
    for (int q = 0; q < static_cast<int>(QueueType::Count); ++q) out[q] = submitted_[q];
}

void DeviceBase::end_frame() {
    FrameRecord rec;
    {
        std::lock_guard lock(frame_mutex_);
        rec.frame = frame_.load(std::memory_order_acquire);
        rec.deferred.swap(pending_);
        if (!spare_deferred_.empty()) {
            pending_.swap(spare_deferred_.back());
            spare_deferred_.pop_back();
        }
    }
    // destroys taken first: the copy of each one's create is pending now, so the batch below precedes the fence values
    flush_uploads();
    in_frame_.store(false, std::memory_order_relaxed);
    std::uint64_t fences[static_cast<int>(QueueType::Count)] = {};
    submitted_values(fences);
    for (int q = 0; q < static_cast<int>(QueueType::Count); ++q) rec.fence[q] = fences[q];
    {
        std::lock_guard lock(frame_mutex_);
        frames_.push_back(std::move(rec));
        ++frame_;
    }
    if (core::profiler_recording()) {
        const FrameStats stats = frame_stats();
        const MemoryTotals totals = memory_totals();
        core::counter("rhi.command_lists", "rhi", static_cast<std::int64_t>(stats.command_lists));
        core::counter("rhi.draws", "rhi", static_cast<std::int64_t>(stats.draws));
        core::counter("rhi.dispatches", "rhi", static_cast<std::int64_t>(stats.dispatches));
        core::counter("rhi.pipeline_misses", "rhi", static_cast<std::int64_t>(stats.pipeline_misses));
        core::counter("rhi.texture_bytes", "rhi", static_cast<std::int64_t>(totals.texture_bytes));
        core::counter("rhi.buffer_bytes", "rhi", static_cast<std::int64_t>(totals.buffer_bytes));
        core::counter("rhi.deferred_bytes", "rhi", static_cast<std::int64_t>(totals.deferred_bytes));
    }
}

namespace {
std::uint64_t archive_hash(std::span<const std::uint8_t> archive) { return core::xxh64(archive.data(), archive.size()); }
constexpr std::string_view kKeysMagic = "jage-pipeline-keys 2 ";
std::string stamp_line(std::uint64_t size, std::uint64_t hash, std::uint64_t identity) {
    char line[64];
    std::snprintf(line, sizeof line, "%llu %016llx %016llx", static_cast<unsigned long long>(size), static_cast<unsigned long long>(hash), static_cast<unsigned long long>(identity));
    return line;
}
// The stamp and the keys of a key list written for `identity`; false for another format, device or a damaged line.
bool parse_pipeline_keys(std::string_view text, std::uint64_t identity, std::uint64_t& size, std::uint64_t& hash, std::unordered_set<std::uint64_t>& keys) {
    if (!text.starts_with(kKeysMagic)) return false;
    std::size_t pos = text.find('\n');
    if (pos == std::string_view::npos) return false;
    const std::string stamp(text.substr(kKeysMagic.size(), pos - kKeysMagic.size()));
    char* end = nullptr;
    size = std::strtoull(stamp.c_str(), &end, 10);
    if (end == stamp.c_str() || *end != ' ') return false;
    hash = std::strtoull(end + 1, &end, 16);
    if (stamp != stamp_line(size, hash, identity)) return false;
    ++pos;
    while (pos < text.size()) {
        const std::size_t stop = text.find('\n', pos);
        const std::string line(text.substr(pos, stop == std::string_view::npos ? std::string_view::npos : stop - pos));
        if (!line.empty()) keys.insert(std::strtoull(line.c_str(), nullptr, 16));
        if (stop == std::string_view::npos) break;
        pos = stop + 1;
    }
    return true;
}
}  // namespace

std::uint64_t pipeline_device_identity(std::string_view backend, std::string_view device, std::string_view driver) noexcept {
    std::uint64_t h = core::xxh64(backend.data(), backend.size());
    h = mix(h, core::xxh64(device.data(), device.size()));
    return mix(h, core::xxh64(driver.data(), driver.size()));
}

std::string stamped_pipeline_keys(std::span<const std::uint8_t> archive, const std::unordered_set<std::uint64_t>& keys, std::uint64_t identity) {
    std::vector<std::uint64_t> sorted(keys.begin(), keys.end());
    std::sort(sorted.begin(), sorted.end());
    std::string text = std::string(kKeysMagic) + stamp_line(archive.size(), archive_hash(archive), identity) + "\n";
    char line[24];
    for (const std::uint64_t k : sorted) { std::snprintf(line, sizeof line, "%016llx\n", static_cast<unsigned long long>(k)); text += line; }
    return text;
}

bool read_stamped_pipeline_keys(std::string_view text, std::span<const std::uint8_t> archive, std::uint64_t identity, std::unordered_set<std::uint64_t>& out) {
    std::uint64_t size = 0, hash = 0;
    std::unordered_set<std::uint64_t> keys;
    if (!parse_pipeline_keys(text, identity, size, hash, keys) || size != archive.size() || hash != archive_hash(archive)) return false;
    out.insert(keys.begin(), keys.end());
    return true;
}

namespace {
std::atomic<std::uint32_t> g_archive_counter{0};
std::string stem_of(const std::string& name, std::size_t suffix) { return name.substr(0, name.size() - suffix); }
bool most_recently_used_first(const platform::FileInfo* a, const platform::FileInfo* b) { return a->modified_ns != b->modified_ns ? a->modified_ns > b->modified_ns : a->name < b->name; }
}  // namespace

std::string new_pipeline_archive_name(const std::string& dir, std::string_view extension) {
    const std::string pid = "pipelines-" + std::to_string(platform::current_process_id()) + "-";
    for (;;) {
        std::string stem = pid + std::to_string(g_archive_counter.fetch_add(1));
        const std::string base = platform::join(dir, stem);
        if (!platform::exists(base + std::string(extension)) && !platform::exists(base + ".keys")) return stem;
    }
}

bool is_pipeline_archive(std::string_view name, std::string_view extension) {
    return name.starts_with("pipelines-") && name.ends_with(extension) && name.find(".tmp-") == std::string_view::npos;
}

std::vector<PipelineArchiveEntry> list_pipeline_archives(const std::string& dir, std::string_view extension, std::uint64_t identity, std::uint32_t& ignored, const PipelineArchiveLimits& limits) {
    std::vector<PipelineArchiveEntry> out;
    std::vector<platform::FileInfo> files;
    if (!platform::list_directory(dir, files)) return out;
    std::vector<const platform::FileInfo*> archives;
    for (const platform::FileInfo& f : files)
        if (is_pipeline_archive(f.name, extension)) archives.push_back(&f);
    std::sort(archives.begin(), archives.end(), most_recently_used_first);
    std::uint64_t bytes = 0;
    for (const platform::FileInfo* f : archives) {
        const std::string keys_path = platform::join(dir, stem_of(f->name, extension.size()) + ".keys");
        platform::FileInfo keys_info;
        PipelineArchiveEntry e;
        std::uint64_t stamped_size = 0;
        std::string text;
        // a link, a folder, a pipe or a device is never opened; nor is a file past the bounds of one start
        if (f->directory || f->link || out.size() >= limits.count || bytes >= limits.bytes || !platform::is_regular_file(platform::join(dir, f->name)) ||
            !platform::is_regular_file(keys_path) || !platform::stat(keys_path, keys_info) || keys_info.size > kPipelineKeyListBytes || !platform::read_text(keys_path, text) ||
            !parse_pipeline_keys(text, identity, stamped_size, e.hash, e.keys) || stamped_size != f->size) {
            ++ignored;
            continue;
        }
        e.name = f->name;
        e.stem = stem_of(f->name, extension.size());
        e.size = f->size;
        e.modified_ns = f->modified_ns;
        bytes += f->size;
        out.push_back(std::move(e));
    }
    return out;
}

bool pipeline_archive_matches(const PipelineArchiveEntry& entry, std::span<const std::uint8_t> bytes) noexcept {
    return bytes.size() == entry.size && archive_hash(bytes) == entry.hash;
}

void touch_pipeline_archives(std::span<const std::string> paths) {
    for (const std::string& p : paths) (void)platform::touch_modified_time(p);
}

std::uint32_t prune_pipeline_archives(const std::string& dir, std::string_view own, std::string_view extension, const PipelineArchiveLimits& limits) {
    std::vector<platform::FileInfo> files;
    if (!platform::list_directory(dir, files)) return 0;
    const std::int64_t now = platform::wall_ns();
    std::vector<const platform::FileInfo*> archives;
    std::uint64_t kept_bytes = 0;
    for (const platform::FileInfo& f : files) {
        if (f.directory) continue;
        if (f.name.find(".tmp-") != std::string::npos) {
            if (now - f.modified_ns > kStalePipelineTempNs) (void)platform::remove_file(platform::join(dir, f.name));
        } else if (is_pipeline_archive(f.name, extension)) {
            if (stem_of(f.name, extension.size()) == own) kept_bytes += f.size;
            else archives.push_back(&f);
        }
    }
    std::sort(archives.begin(), archives.end(), most_recently_used_first);
    std::unordered_set<std::string> kept{std::string(own)};
    std::uint32_t removed = 0;
    for (const platform::FileInfo* a : archives) {
        if (kept.size() < limits.count && kept_bytes < limits.bytes && now - a->modified_ns <= limits.max_age_ns) {
            kept.insert(stem_of(a->name, extension.size()));
            kept_bytes += a->size;
            continue;
        }
        if (platform::remove_file(platform::join(dir, a->name))) ++removed;
    }
    for (const platform::FileInfo& f : files)  // key lists whose archive is gone
        if (!f.directory && f.name.starts_with("pipelines-") && f.name.ends_with(".keys") && f.name.find(".tmp-") == std::string_view::npos && !kept.contains(stem_of(f.name, 5)))
            (void)platform::remove_file(platform::join(dir, f.name));
    return removed;
}

ComputeEntryNeeds compute_entry_needs(std::string_view entry, std::uint32_t storage_blocks, std::uint32_t image_uniforms, const std::uint32_t threadgroup[3], std::uint32_t shared_bytes) noexcept {
    ComputeEntryNeeds n;
    n.entry = entry;
    n.storage_blocks = storage_blocks;
    n.image_uniforms = image_uniforms;
    const std::uint64_t inv = static_cast<std::uint64_t>(threadgroup[0]) * std::max(1u, threadgroup[1]) * std::max(1u, threadgroup[2]);
    n.invocations = inv > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<std::uint32_t>(inv);
    n.shared_bytes = shared_bytes;
    return n;
}

std::string compute_entry_limit_excess(const Capabilities& caps, const ComputeEntryNeeds& needs) {
    if (!caps.compute) return "compute is unavailable";
    if (needs.image_uniforms > 0u && !caps.storage_textures) return "storage textures are unavailable";
    if (needs.storage_blocks > caps.max_compute_storage_blocks)
        return "compute needs " + std::to_string(needs.storage_blocks) + " storage blocks, device has " + std::to_string(caps.max_compute_storage_blocks);
    if (needs.image_uniforms > caps.max_compute_image_uniforms)
        return "compute needs " + std::to_string(needs.image_uniforms) + " image uniforms, device has " + std::to_string(caps.max_compute_image_uniforms);
    if (needs.invocations > caps.max_compute_invocations)
        return "compute needs " + std::to_string(needs.invocations) + " workgroup invocations, device has " + std::to_string(caps.max_compute_invocations);
    if (needs.shared_bytes > caps.max_compute_shared_bytes)
        return "compute needs " + std::to_string(needs.shared_bytes) + " shared bytes, device has " + std::to_string(caps.max_compute_shared_bytes);
    return {};
}

bool compute_family_supported(const Capabilities& caps, std::string_view family, std::span<const ComputeEntryNeeds> entries, std::string_view fallback_form, std::string_view channel) {
    if (!caps.compute) {
        core::emit(core::Severity::Warning, channel, std::string(family) + ": compute is unavailable; using " + std::string(fallback_form));
        return false;
    }
    for (const ComputeEntryNeeds& e : entries) {
        const std::string excess = compute_entry_limit_excess(caps, e);
        if (!excess.empty()) {
            const std::string name = e.entry.empty() ? std::string(family) : (std::string(family) + " (" + std::string(e.entry) + ")");
            core::emit(core::Severity::Warning, channel, name + ": " + excess + "; using " + std::string(fallback_form));
            return false;
        }
    }
    return true;
}

}  // namespace jage::rhi
