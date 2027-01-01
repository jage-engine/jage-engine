// source: own, manual 15 "The mip limit in a running game"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <memory>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include "loader_threads.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/renderer/renderer.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/jobs/jobs.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/time.hpp"
#include "jage/renderer/gpu.hpp"
#include "shared_content.hpp"

namespace jage::renderer {
namespace {
// The store's mip_skip at another limit: the top levels left out, down to a smallest top of 4 texels.
std::uint32_t skip_at(std::uint32_t limit, const rhi::TextureDesc& full) noexcept {
    return assets::mip_skip_at(limit, full.width, full.height, full.mips);
}
rhi::TextureDesc at_level(const rhi::TextureDesc& full, std::uint32_t skip) noexcept {
    rhi::TextureDesc d = full;
    d.width = std::max(1u, full.width >> skip);
    d.height = std::max(1u, full.height >> skip);
    d.mips = full.mips - skip;
    return d;
}
std::uint32_t layers_of(const rhi::TextureDesc& d) noexcept { return std::max(1u, d.layers); }
std::atomic<std::uint32_t> g_store_serial{0};
std::uint32_t edge_at(const rhi::TextureDesc& full, std::uint32_t skip) noexcept { return std::max(1u, std::max(full.width, full.height) >> skip); }
// By more than half a level, so sides that are no powers of two pair up.
bool coarser(std::uint32_t edge, std::uint32_t than) noexcept { return std::uint64_t{than} * 2 > std::uint64_t{edge} * 3; }
}  // namespace

std::uint32_t TextureStore::add_streamed_mips(std::string_view key, std::span<const assets::Image> mips) {
    if (mips.empty()) return 0;
    rhi::TextureDesc full;
    full.width = mips.front().width;
    full.height = mips.front().height;
    full.mips = static_cast<std::uint32_t>(mips.size());
    return add_chain(key, mips, skip_at(full.mips, full), rhi::BindlessResidency::Window);
}

std::uint32_t TextureStore::upload_chain(std::string_view key, const rhi::TextureDesc& full, std::span<const Bytes> levels, std::uint32_t skip, rhi::Format spilled_as,
                                         std::shared_ptr<const assets::TextureHead> source) {
    const std::uint32_t layers = layers_of(full);
    if (full.mips == 0 || skip >= full.mips || levels.size() != static_cast<std::size_t>(layers) * full.mips) return 0;
    std::vector<Bytes> kept;
    kept.reserve(static_cast<std::size_t>(layers) * (full.mips - skip));
    for (std::uint32_t l = 0; l < layers; ++l) for (std::uint32_t m = skip; m < full.mips; ++m) kept.push_back(levels[static_cast<std::size_t>(l) * full.mips + m]);
    const rhi::TextureDesc desc = kept_levels(full, skip);
    const std::uint32_t index = upload(key, desc, kept);
    if (index == 0) return 0;
    std::vector<std::uint64_t> level_bytes;
    std::vector<std::vector<std::uint8_t>> left_out;
    split_chain(full, levels, skip, spilled_as, level_bytes, left_out);
    return keep_chain(key, full, desc, skip, index, spilled_as, std::move(level_bytes), std::move(left_out), std::move(source));
}

void TextureStore::split_chain(const rhi::TextureDesc& full, std::span<const Bytes> levels, std::uint32_t skip, rhi::Format spilled_as, std::vector<std::uint64_t>& level_bytes, std::vector<std::vector<std::uint8_t>>& left_out) {
    for (std::uint32_t m = 0; m < full.mips; ++m)
        level_bytes.push_back(spilled_as != rhi::Format::Unknown && m < skip ? std::uint64_t{std::max(1u, full.width >> m)} * std::max(1u, full.height >> m) * 4 : levels[m].size());
    left_out.resize(skip);
    for (std::uint32_t m = 0; m < skip; ++m)
        for (std::uint32_t l = 0; l < layers_of(full); ++l) {
            const Bytes b = levels[static_cast<std::size_t>(l) * full.mips + m];
            left_out[m].insert(left_out[m].end(), b.begin(), b.end());
        }
}

std::uint32_t TextureStore::keep_chain(std::string_view key, const rhi::TextureDesc& full, const rhi::TextureDesc& desc, std::uint32_t skip, std::uint32_t index, rhi::Format spilled_as,
                                       std::vector<std::uint64_t> level_bytes, std::vector<std::vector<std::uint8_t>> left_out,
                                       std::shared_ptr<const assets::TextureHead> source) {
    Chain c;
    c.full = desc;
    c.full.width = full.width;
    c.full.height = full.height;
    c.full.mips = full.mips;
    c.skip = skip;
    c.serial = ++chain_serial_;
    c.spilled_as = spilled_as;
    c.encoded = spilled_as == rhi::Format::Unknown ? 0 : skip;
    c.level_bytes = std::move(level_bytes);
    // The original file, or one spill per missing level for a chain made in memory.
    if (source && source->read && source->sizes.size() >= full.mips) {
        c.spilled = full.mips;
        c.head_failed = std::make_shared<std::atomic<bool>>(false);
        if (full.format != source->format) { c.spilled_as = source->format; c.encoded = full.mips; }
        c.source = std::move(source);
    } else if (skip > 0 && !coarsest_only_) {
        auto files = std::make_shared<SpillFiles>();
        for (std::uint32_t m = 0; m < skip; ++m) {
            mip_stats_.spilled_bytes += left_out[m].size();
            files->emplace_back(spill_path(c.serial, m), std::move(left_out[m]));
        }
        c.spilled = skip;
        c.writing = spill(std::string(key), [files] { return std::move(*files); });
    }
    // the size of the whole chain: a material's texel size does not follow the limit
    sizes_[std::string(key)] = {full.width, full.height};
    c.index = index;
    c.coarsest = skip_at(full.mips, full);
    for (std::uint32_t m = 0; m < full.mips; ++m) {
        const auto bytes = c.level_bytes[m] * layers_of(full);
        c.total_bytes += bytes;
        if (m >= c.coarsest) c.tail_bytes += bytes;
        if (m >= skip) c.live_bytes += bytes;
    }
    auto& chain = chains_[std::string(key)];
    chain = std::move(c);
    stream_sources_.clear();
    return index;
}

std::string TextureStore::spill_path(std::uint32_t serial, std::uint32_t level) {
    if (spill_dir_.empty()) {
        spill_dir_ = platform::join(platform::process_temp_path(), "mips-" + std::to_string(++g_store_serial));
    }
    return platform::join(spill_dir_, std::to_string(serial) + "-" + std::to_string(level) + ".bin");
}

std::shared_ptr<jobs::Counter> TextureStore::spill(std::string key, std::function<SpillFiles()> make, rhi::BufferHandle buffer) {
    // a level that does not reach its file is said once a store; a later raise of its chain keeps the levels it has
    auto write = [key = std::move(key), make = std::move(make), failed = spill_failed_, dir = spill_dir_] {
        // the folder's name changes when its own went and another lies there: nothing is written beside it
        const bool ours = dir.starts_with(platform::process_temp_directory() + "/") && platform::create_directories(dir);
        const SpillFiles files = make();
        // only this process reads them back: no sync, and a file already here is an ended process's of the same id
        for (const auto& [path, bytes] : files) {
            if (ours) (void)platform::remove_file(path);
            if (!ours || bytes.empty() || !platform::create_exclusive(path, bytes, nullptr, false))
                if (!failed->exchange(true)) core::emit(core::Severity::Error, "renderer", "texture " + key + ": a left-out level did not reach its file in " + dir + "; a higher limit keeps the levels it has");
        }
    };
    SpillJob job;
    job.buffer = buffer;
    job.done = std::make_shared<jobs::Counter>();
    if (jobs::started()) {
        jobs::JobDesc jd;
        jd.name = "texture-mip-spill";
        jd.background = true;
        jd.subsystem = "renderer";
        jd.signal = job.done.get();
        jd.fn = std::move(write);
        jobs::run(std::move(jd));
    } else {
        write();
    }
    spill_jobs_.push_back(std::move(job));
    return spill_jobs_.back().done;
}

void TextureStore::attach_head(const std::string& key, assets::TextureHead head) {
    const auto found = chains_.find(key);
    if (found == chains_.end() || head.sizes.empty()) return;
    auto& c = found->second;
    const auto n = static_cast<std::uint32_t>(head.sizes.size());
    const auto skip = assets::mip_skip_at(n, head.width, head.height, n);
    if (coarsest_only_ || !skip || !c.full.mips || c.full.mips > n - skip || c.skip || c.full.width != head.width >> skip || c.full.height != head.height >> skip) return;
    c.full.width = head.width;
    c.full.height = head.height;
    c.full.mips += skip;
    c.coarsest = c.skip = c.spilled = skip;
    c.managed = restoring_ = true;
    c.target = 0;
    c.tail_bytes = c.total_bytes = c.live_bytes;
    sizes_[key] = {head.width, head.height};
    auto bytes = head.sizes;
    if (c.full.format != head.format) {
        c.spilled_as = head.format;
        c.encoded = skip;
        for (std::uint32_t i = 0; i < skip; ++i)
            bytes[i] = std::uint64_t{head.width >> i} * (head.height >> i) * rhi::format_bytes_per_block(c.full.format);
    }
    c.level_bytes.insert(c.level_bytes.begin(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(skip));
    for (std::uint32_t i = 0; i < skip; ++i) c.total_bytes += bytes[i];
    stream_sources_.clear();
    c.head_failed = std::make_shared<std::atomic<bool>>(false);
    c.source = std::make_shared<const assets::TextureHead>(std::move(head));
    if (c.source->read) { c.spilled = c.full.mips; return; }
    if (c.source->local.size() != n) { source_failed(key, c, "texture levels missing"); return; }
    std::vector<std::string> paths;
    for (std::uint32_t i = 0; i < skip; ++i) {
        paths.push_back(spill_path(c.serial, i));
        mip_stats_.spilled_bytes += c.source->local[i].bytes.size();
    }
    c.writing = spill(key, [source = c.source, paths = std::move(paths)] {
        SpillFiles files;
        for (std::size_t i = 0; i < paths.size(); ++i) files.emplace_back(paths[i], source->local[i].bytes);
        return files;
    });
}

void TextureStore::retry_texture(const std::string& key, Chain& c) {
    c.retry = 60;
    c.changed();
    if (!streaming_ && c.head_failed) c.managed = restoring_ = true;
    if (!std::exchange(c.warned_retry, true))
        core::emit(core::Severity::Warning, "renderer", "texture " + key + ": could not replace its levels, retrying in 60 frames");
}

void TextureStore::source_failed(const std::string& key, Chain& c, const std::string& reason) {
    if (!c.head_failed || c.head_failed->exchange(true)) return;
    c.first_view = false;
    core::emit(core::Severity::Warning, "renderer", "texture " + key + ": " + reason + ", keeping " + std::to_string(c.full.mips - c.skip) + " levels");
}

bool TextureStore::head_pending(const std::string& key) const {
    const auto it = chains_.find(key);
    return it != chains_.end() && it->second.first_view && !head_whole(key);
}

bool TextureStore::head_whole(const std::string& key) const {
    const auto it = chains_.find(key);
    if (it == chains_.end()) return true;
    const auto& c = it->second;
    const auto target = streaming_ && c.managed ? c.target : skip_at(mip_limit_, c.full);
    return !c.retry && (!c.head_failed || c.failed() || c.skip <= target);
}

struct TextureStore::CameraChange {
    explicit CameraChange(TextureStore& owner) : store(owner) {}
    ~CameraChange() { store.give_up(std::move(made)); }
    TextureStore& store;
    rhi::TextureDesc desc{};
    std::vector<LevelFile> files;
    std::vector<Bytes> levels;
    std::vector<Sub> subs;
    LoadedTexture made;
    LoaderThreads::Detail rank{};
    std::uint64_t staging = 0, reserved = 0;
    std::int64_t created = 0;
    std::string error;
    std::atomic<bool> wanted{true}, ended{false};
    bool ready = false, missing = false;

    void prepare(LoadUploads::Batch* batch, LoadUploads::Wait wait) {
        if (!wanted.load(std::memory_order_acquire)) return;
        read_level_files(files);
        rhi::TextureDesc top = desc;
        top.mips = static_cast<std::uint32_t>(files.size());
        const auto layers = layers_of(desc);
        for (std::uint32_t l = 0; l < layers; ++l) for (const auto& file : files) {
            if (!file.ok || file.bytes.size() % layers) {
                missing = true;
                error = file.error.empty() ? "missing texture levels" : file.error;
                return;
            }
            const auto one = file.bytes.size() / layers;
            levels.push_back(std::span(file.bytes).subspan(l * one, one));
        }
        if (!levels.empty()) {
            staging = staging_layout(top, levels.size(), subs);
            if (!levels_whole(top, levels, subs)) { missing = true; error = "invalid texture levels"; return; }
        }
        if (!batch) { ready = true; return; }
        LoadUploads::Room room;
        if (staging) {
            room = batch->reserve(staging, wait);
            if (!room.valid()) return;
            write_levels(room.to, top, levels, subs);
        }
        levels.clear();
        files.clear();
        const auto start = platform::thread_cpu_ns();
        made.texture = store.device_.create_texture(desc);
        created = platform::thread_cpu_ns() - start;
        if (!made.texture.valid()) return;
        if (staging) {
            auto* list = batch->list();
            if (!list) return;
            record_copies(*list, made.texture, room.buffer, subs, rhi::ResourceState::Common, rhi::ResourceState::Common, room.offset);
            made.ticket = batch->ticket();
        }
        ready = true;
    }

    bool on_owner(Chain& c) {
        if (staging) {
            c.upload_slot = store.acquire_region_buffer(staging);
            if (c.upload_slot == kNoSlot) return false;
            const auto buffer = store.region_buffers_[c.upload_slot].buffer;
            auto* mapped = static_cast<std::uint8_t*>(store.device_.map(buffer));
            if (!mapped) return false;
            auto top = desc;
            top.mips = static_cast<std::uint32_t>(files.size());
            write_levels(mapped, top, levels, subs);
            store.device_.unmap(buffer);
            c.upload_subs = std::move(subs);
        }
        made.texture = store.device_.create_texture(desc);
        return made.texture.valid();
    }
};

LoaderThreads& TextureStore::mip_loaders() {
    if (renderer_) return renderer_->loader_threads();
    if (!local_loaders_) local_loaders_ = std::make_shared<LoaderThreads>(device_);
    return *local_loaders_;
}

void TextureStore::start_change(const std::string& key, Chain& c, LoaderThreads& threads, std::uint64_t bytes) {
    auto task = std::make_shared<CameraChange>(*this);
    request_mips(key, c, c.target, task->files);
    if (!c.reading) return;
    c.change = task;
    task->reserved = bytes;
    task->rank = {c.priority, static_cast<double>(c.held_pixels)};
    task->desc = at_level(c.full, c.next_skip);
    task->desc.name = "renderer-texture-limit";
    std::vector<std::string> paths;
    if (!task->files.empty() && task->files.front().source && !task->files.front().path.empty()) paths.push_back(task->files.front().path);
    threads.run(task.get(), [task](LoadUploads::Batch* batch, LoadUploads::Wait wait) {
        task->prepare(batch, wait);
        task->ended.store(true, std::memory_order_release);
        task->ended.notify_all();
    }, std::move(paths), task->rank, &task->wanted);
}

bool TextureStore::poll_changes() {
    bool all = true, copied = false;
    auto& threads = mip_loaders();
    const bool owner = !threads.uploads();
    std::vector<decltype(chains_)::value_type*> ready;
    for (auto& pair : chains_) {
        const auto& task = pair.second.change;
        if (!task) continue;
        if (!task->ended.load(std::memory_order_acquire) || !task->made.ticket.ended()) { all = false; continue; }
        ready.push_back(&pair);
    }
    if (owner) std::stable_sort(ready.begin(), ready.end(), [](const auto* a, const auto* b) {
        const auto x = a->second.change->rank, y = b->second.change->rank;
        return x.priority != y.priority ? x.priority > y.priority : x.height > y.height;
    });
    for (auto* pair : ready) {
        auto& [key, c] = *pair;
        auto& task = *c.change;
        if (!task.wanted.load(std::memory_order_acquire)) { discard_next(c); continue; }
        if (task.missing) {
            if (!c.head_failed) c.head_failed = std::make_shared<std::atomic<bool>>(false);
            source_failed(key, c, task.error);
            discard_next(c);
            continue;
        }
        if (owner && copied && platform::monotonic_ns() >= mip_until_) { all = false; continue; }
        if (!task.ready || task.made.ticket.state() != UploadState::Done || (owner && !task.on_owner(c))) {
            discard_next(c);
            retry_texture(key, c);
            continue;
        }
        if (!owner && task.staging) threads.uploads()->order_frame(task.made.ticket);
        stream_stats_.creation_job_ns += task.created;
        for (auto m = c.next_skip; m < c.skip; ++m) mip_stats_.reread_bytes += c.level_bytes[m] * layers_of(c.full);
        c.next = std::exchange(task.made.texture, {});
        c.reading = c.recorded = false;
        c.change.reset();
        ++unrecorded_;
        copied = true;
    }
    return all;
}

void TextureStore::cancel_loads() {
    cancel_fine();
    for (auto& pair : chains_) if (auto& task = pair.second.change) task->wanted.store(false, std::memory_order_release);
}

void TextureStore::discard_next(Chain& c) {
    if (c.change) {
        c.change->wanted.store(false, std::memory_order_release);
        if (!c.change->ended.load(std::memory_order_acquire) || !c.change->made.ticket.ended())
            cancelled_.push_back(std::move(c.change));
        else c.change.reset();
    }
    if (c.upload_slot != kNoSlot) region_buffers_[c.upload_slot].held = false;
    c.upload_slot = kNoSlot;
    c.upload_subs.clear();
    if (c.next.valid()) {
        if (!c.recorded && !c.reading) --unrecorded_;
        device_.destroy(c.next);
    }
    if (c.readback.valid()) device_.destroy(c.readback);
    c.next = {};
    c.readback = {};
    c.read.clear();
    c.readback_subs.clear();
    c.next_levels.clear();
    c.reading = c.recorded = false;
    c.submitted = 0;
}

void TextureStore::forget_chain(std::string_view key) {
    const auto it = chains_.find(key);
    if (it == chains_.end()) return;
    const Chain& c = it->second;
    std::vector<std::string> files;
    if (!c.source || !c.source->read)
        for (std::uint32_t m = 0; m < c.spilled; ++m) files.push_back(spill_path(c.serial, m));
    if (!files.empty()) {
        // off the frame, and behind the job that still writes or reads them
        SpillJob job;
        job.after = c.reading && level_job_.done ? level_job_.done : c.writing;
        auto drop = [files = std::move(files)] { for (const std::string& file : files) (void)platform::remove_file(file); };
        if (jobs::started()) {
            job.done = std::make_shared<jobs::Counter>();
            jobs::run(jobs::JobDesc{.name = "texture-mip-remove", .subsystem = "renderer", .fn = std::move(drop), .signal = job.done.get(), .wait_for = job.after.get(), .background = true});
            spill_jobs_.push_back(std::move(job));
        } else {
            drop();
        }
    }
    discard_next(it->second);
    cancel_fine(&it->first);
    stream_sources_.clear();
    chains_.erase(it);
}

void TextureStore::release_chains() {
    cancel_loads();
    local_loaders_.reset();
    if (level_job_.done && jobs::started()) jobs::wait(*level_job_.done);
    reset_level_job();
    for (SpillJob& j : spill_jobs_) {
        if (j.done && jobs::started()) jobs::wait(*j.done);
        if (j.buffer.valid()) device_.destroy(j.buffer);
    }
    spill_jobs_.clear();
    for (auto& [key, c] : chains_) discard_next(c);
    cancelled_.clear();
    stream_sources_.clear();
    chains_.clear();
    if (!spill_dir_.empty()) (void)platform::remove_directory(spill_dir_);
}

void TextureStore::wait_mip_writes() {
    for (SpillJob& j : spill_jobs_) if (j.done && jobs::started()) jobs::wait(*j.done);
}

void TextureStore::reset_level_job() { level_job_ = {}; }

void TextureStore::stage_mip_limit(std::uint32_t levels) {
    if (coarsest_only_) { mip_limit_ = levels; return; }
    stream_sources_.clear();
    cancel_fine();
    if (stream_pending_) for (auto& [key, c] : chains_) if (c.change || c.next.valid()) discard_next(c);
    tier_pending_ = true;
    stream_pending_ = false;
    mip_limit_ = levels;  // a chain bound while the change is pending binds at the new limit
    // a level a read needs may still be in a spill job; an earlier stage's reads finish into their chains
    wait_mip_writes();
    if (level_job_.done && jobs::started()) jobs::wait(*level_job_.done);
    (void)mip_limit_read();
    std::vector<LevelFile> files;
    for (auto& [key, c] : chains_) {
        const auto limit = skip_at(levels, c.full);
        if (c.skip > limit) c.changed();
        request_mips(key, c, streaming_ && c.managed ? std::max(c.skip, limit) : limit, files);
    }
    read_mip_levels(std::move(files));
}

void TextureStore::request_mips(const std::string& key, Chain& c, std::uint32_t want, std::vector<LevelFile>& files) {
    if (c.next.valid() || c.reading) {
        if (c.next_skip == want) return;
        discard_next(c);
    }
    if (want == c.skip || (want < c.skip && c.failed())) return;
    if (want < c.skip && c.spilled < c.skip) {
        core::emit(core::Severity::Warning, "renderer", "texture " + key + ": its left-out levels are not in their files; it keeps " + std::to_string(c.full.mips - c.skip) + " levels");
        return;
    }
    c.next_skip = want;
    c.reading = true;
    const auto source = c.source && c.source->read ? c.source : nullptr;
    for (std::uint32_t m = want; m < c.skip; ++m)
        files.push_back(LevelFile{key, source ? source->file : spill_path(c.serial, m), m, {}, false, m < c.encoded ? c.spilled_as : rhi::Format::Unknown,
                                  std::max(1u, c.full.width >> m), std::max(1u, c.full.height >> m), source, {}});
    ++mip_stats_.staged;
}

void TextureStore::read_level_files(std::vector<LevelFile>& files) {
    for (std::size_t i = 0; i < files.size();) {
        LevelFile& f = files[i];
        if (!f.source) { f.ok = platform::read_file(f.path, f.bytes); ++i; continue; }
        const auto& source = *f.source;
        std::size_t end = i + 1;
        while (end < files.size() && files[end].source == f.source && files[end].level == f.level + end - i) ++end;
        const auto start = source.offset(f.level), count = source.offset(f.level + end - i) - start;
        std::vector<std::uint8_t> bytes;
        const bool ok = count <= SIZE_MAX && source.read(start, static_cast<std::size_t>(count), bytes, f.error) && bytes.size() == count;
        for (; i < end; ++i) {
            LevelFile& part = files[i];
            part.ok = ok;
            if (!ok) continue;
            const auto slice = std::span(bytes).subspan(static_cast<std::size_t>(source.offset(part.level) - start),
                                                        static_cast<std::size_t>(source.sizes[part.level]));
            part.bytes.assign(slice.begin(), slice.end());
        }
    }
    for (LevelFile& f : files) {
        if (!f.ok || f.decode == rhi::Format::Unknown) continue;
        f.ok = decode_level(f);
    }
}

void TextureStore::read_mip_levels(std::vector<LevelFile> files) {
    level_job_.files = std::make_shared<std::vector<LevelFile>>(std::move(files));
    level_job_.done = std::make_shared<jobs::Counter>();
    auto read = [queue = level_job_.files] { read_level_files(*queue); };
    if (level_job_.files->empty()) return;
    if (!jobs::started()) { read(); return; }
    jobs::JobDesc jd;
    jd.name = "texture-mip-levels";
    jd.subsystem = "renderer";
    jd.signal = level_job_.done.get();
    jd.fn = std::move(read);
    jobs::run(std::move(jd));
}

void TextureStore::unstage_mip_limit(std::uint32_t committed_limit) {
    if (level_job_.done && jobs::started()) jobs::wait(*level_job_.done);
    reset_level_job();
    tier_pending_ = false;
    mip_limit_ = committed_limit;
    for (auto& [key, c] : chains_) {
        if (c.next.valid() || c.readback.valid() || c.reading || !c.next_levels.empty()) discard_next(c);
    }
}

std::uint32_t TextureStore::staged_mip_chains() const noexcept {
    std::uint32_t n = 0;
    for (const auto& [key, c] : chains_) if (c.next.valid() || c.reading) ++n;
    return n;
}

bool TextureStore::mip_limit_read() {
    if (stream_pending_ && !tier_pending_) return poll_changes();
    if (!level_job_.done) return true;
    if (!level_job_.done->done()) return false;
    std::vector<LevelFile> files = std::move(*level_job_.files);
    reset_level_job();
    for (auto& [key, c] : chains_) {
        if (!c.reading) continue;
        const std::uint32_t layers = layers_of(c.full);
        if (c.next_skip < c.skip) {
            const std::uint32_t count = c.skip - c.next_skip;
            if (c.upload_slot == kNoSlot) c.next_levels.assign(static_cast<std::size_t>(layers) * count, {});
            bool ok = true;
            std::string why;
            for (std::uint32_t m = c.next_skip; ok && m < c.skip; ++m) {
                const auto f = std::find_if(files.begin(), files.end(), [&](const LevelFile& x) { return x.level == m && x.key == key; });
                const std::uint64_t each = c.level_bytes[m];
                ok = f != files.end() && f->ok && (c.upload_slot != kNoSlot || f->bytes.size() == each * layers);
                if (!ok && f != files.end()) why = f->error;
                if (ok) mip_stats_.reread_bytes += each * layers;
                if (c.upload_slot != kNoSlot) continue;
                if (ok && layers == 1) c.next_levels[m - c.next_skip] = std::move(f->bytes);
                for (std::uint32_t l = 0; ok && layers > 1 && l < layers; ++l) {
                    const auto from = f->bytes.begin() + static_cast<std::ptrdiff_t>(each * l);
                    c.next_levels[static_cast<std::size_t>(l) * count + (m - c.next_skip)].assign(from, from + static_cast<std::ptrdiff_t>(each));
                }
            }
            if (!ok) {
                if (c.head_failed) {
                    source_failed(key, c, why.empty() ? "missing texture levels" : why);
                    discard_next(c);
                    continue;
                }
                core::emit(core::Severity::Warning, "renderer", "texture " + key + ": its left-out levels did not read back from " + spill_dir_ + "; it keeps " + std::to_string(c.full.mips - c.skip) + " levels");
                discard_next(c);
                c.retry = 60;
                continue;
            }
        }
        if (!c.next.valid()) {
            auto d = at_level(c.full, c.next_skip);
            d.name = "renderer-texture-limit";
            c.next = device_.create_texture(d);
            if (!c.next.valid()) { discard_next(c); retry_texture(key, c); continue; }
        }
        c.reading = false;
        c.recorded = false;
        c.submitted = 0;
        ++unrecorded_;
    }
    return true;
}

void TextureStore::record_chain_copies(rhi::CommandList& list, std::vector<rhi::BufferHandle>& staging) {
    if (unrecorded_ == 0) return;
    // readback rows padded to 256 bytes and subresources at 512-byte offsets, as make_staging lays out an upload
    auto readback_layout = [](const rhi::TextureDesc& top, std::uint32_t count, std::uint32_t layers, std::vector<Sub>& subs) {
        std::uint64_t total = 0;
        const std::uint32_t bw = rhi::format_block_width(top.format), bh = rhi::format_block_height(top.format);
        for (std::uint32_t l = 0; l < layers; ++l)
            for (std::uint32_t m = 0; m < count; ++m) {
                const std::uint32_t w = (std::max(1u, top.width >> m) + bw - 1) / bw, h = (std::max(1u, top.height >> m) + bh - 1) / bh;
                const std::uint32_t pitch = (w * rhi::format_bytes_per_block(top.format) + 255u) & ~255u;
                subs.push_back(Sub{total, pitch, w, h, l, m, false});
                total += ((static_cast<std::uint64_t>(pitch) * h) + 511u) & ~std::uint64_t{511u};
            }
        return total;
    };
    for (auto& [key, c] : chains_) {
        if (!c.next.valid() || c.reading || c.recorded) continue;
        c.recorded = true;
        --unrecorded_;
        const auto it = descs_.find(key);
        if (it == descs_.end()) continue;
        const rhi::TextureHandle live = it->second.first;
        // a texture uploaded this frame still waits for its first barrier in CopyDest
        const auto pending = std::find(fresh_.begin(), fresh_.end(), live);
        const rhi::ResourceState live_state = pending != fresh_.end() ? rhi::ResourceState::CopyDest : rhi::ResourceState::ShaderRead;
        if (pending != fresh_.end()) fresh_.erase(pending);
        const rhi::TextureBarrier to_copy[] = {{live, live_state, rhi::ResourceState::CopySource}, {c.next, rhi::ResourceState::Common, rhi::ResourceState::CopyDest}};
        list.barrier(to_copy, {});
        const std::uint32_t layers = layers_of(c.full);
        // the levels both limits keep, GPU to GPU
        for (std::uint32_t m = std::max(c.skip, c.next_skip); m < c.full.mips; ++m)
            for (std::uint32_t l = 0; l < layers; ++l) {
                rhi::TextureRegion src, dst;
                src.mip = m - c.skip; src.layer = l;
                dst.mip = m - c.next_skip; dst.layer = l;
                list.copy_texture(live, src, c.next, dst);
            }
        bool keep = false;
        // the levels read from their files
        if (c.upload_slot != kNoSlot) {
            RegionBuffer& upload = region_buffers_[c.upload_slot];
            record_copies(list, c.next, upload.buffer, c.upload_subs, rhi::ResourceState::CopyDest, rhi::ResourceState::CopyDest);
            upload.recorded = true;
            c.upload_slot = kNoSlot;
            c.upload_subs.clear();
        } else if (!c.next_levels.empty()) {
            rhi::TextureDesc d = at_level(c.full, c.next_skip);
            d.mips = c.skip - c.next_skip;
            std::vector<Sub> subs;
            const rhi::BufferHandle b = make_staging(d, views(c.next_levels), subs);
            if (!b.valid()) keep = true;
            else for (const Sub& s : subs) {
                rhi::TextureRegion region;
                region.layer = s.layer;
                region.mip = s.mip;
                list.copy_buffer_to_texture(b, s.offset, s.pitch, c.next, region);
            }
            if (b.valid()) staging.push_back(b);
            c.next_levels.clear();
        }
        // the levels the new limit leaves out that no file holds yet, read back from the bound texture
        const std::uint32_t first = std::max(c.spilled, c.skip);
        if (first < c.next_skip) {
            std::vector<Sub> subs;
            const std::uint64_t bytes = readback_layout(at_level(c.full, first), c.next_skip - first, layers, subs);
            rhi::BufferDesc bd;
            bd.size = bytes;
            bd.usage = rhi::BufferUsage::CopyDest;
            bd.memory = rhi::MemoryKind::Readback;
            bd.name = "texture-left-out-levels";
            c.readback = device_.create_buffer(bd);
            if (!c.readback.valid()) {
                // the levels it would leave out have no file to come back from: it keeps them
                keep = true;
            }
            if (c.readback.valid()) {
                for (const Sub& s : subs) {
                    rhi::TextureRegion region;
                    region.layer = s.layer;
                    region.mip = first - c.skip + s.mip;
                    list.copy_texture_to_buffer(live, region, c.readback, s.offset, s.pitch);
                }
                c.readback_subs = std::move(subs);
            }
        }
        const rhi::TextureBarrier to_read[] = {{live, rhi::ResourceState::CopySource, rhi::ResourceState::ShaderRead}, {c.next, rhi::ResourceState::CopyDest, rhi::ResourceState::ShaderRead}};
        list.barrier(to_read, {});
        if (keep) { discard_next(c); retry_texture(key, c); }
    }
}

void TextureStore::uploads_submitted(std::uint64_t graphics_value, bool accepted) {
    for (RegionBuffer& b : region_buffers_) if (b.held && b.recorded) { b.value = graphics_value; b.held = false; b.recorded = false; }
    for (auto& [key, c] : chains_) if (c.next.valid() && c.recorded && c.submitted == 0) {
        if (accepted && graphics_value != 0) c.submitted = graphics_value;
        else { discard_next(c); retry_texture(key, c); }
    }
}

bool TextureStore::mip_limit_ready() {
    if (!mip_limit_read() || unrecorded_ != 0) return false;
    const std::uint64_t done = device_.completed_value(rhi::QueueType::Graphics);
    for (auto& [key, c] : chains_) if (c.next.valid()) {
        if (!c.submitted) return false;
        if (device_.submit_state(rhi::QueueType::Graphics, c.submitted) == rhi::SubmitState::Failed) {
            discard_next(c);
            retry_texture(key, c);
        } else if (c.submitted > done) return false;
    }
    for (auto& [key, c] : chains_) {
        if (!c.next.valid() || !c.readback.valid()) continue;
        c.read.ask(device_, c.readback);
        if (!c.read.ready(device_)) return false;
    }
    return true;
}

void TextureStore::wait_mip_limit() {
    const core::LoadWait wait("texture levels");
    for (auto& [key, c] : chains_) if (c.change) {
        c.change->ended.wait(false, std::memory_order_acquire);
        mip_loaders().wait(c.change->made.ticket);
    }
    if (level_job_.done && jobs::started()) jobs::wait(*level_job_.done);
    std::uint64_t last = 0;
    for (const auto& [key, c] : chains_) if (c.next.valid()) last = std::max(last, c.submitted);
    if (last != 0) device_.wait(rhi::QueueType::Graphics, last);
}

void TextureStore::finish_rebind(const std::string& key, Chain& c) {
    const auto it = descs_.find(key);
    const auto layers = layers_of(c.full);
    std::erase(fresh_, it->second.first);
    if (shared_ == nullptr || shared_->leave(it->second.first, this, true)) device_.destroy(it->second.first);
    std::replace(textures_.begin(), textures_.end(), it->second.first, c.next);
    rhi::TextureDesc d = at_level(c.full, c.next_skip);
    it->second = {c.next, d};
    std::uint64_t bytes = 0;
    for (std::uint32_t m = c.next_skip; m < c.full.mips; ++m) bytes += c.level_bytes[m] * layers;
    std::uint64_t& counted = image_bytes_by_key_[key];
    image_bytes_ = image_bytes_ - counted + bytes;
    counted = bytes;
    c.live_bytes = bytes;
    mip_counts_[key] = d.mips;
    if (const auto a = aliases_.find(key); a != aliases_.end()) for (const std::string& alias : a->second) mip_counts_[alias] = d.mips;
    c.retry = 0;
    if (c.next_skip > c.skip) c.changed();
    c.skip = c.next_skip;
    c.next = {};
    c.recorded = false;
    c.submitted = 0;
}

std::uint32_t TextureStore::commit_mip_limit() {
    std::uint32_t rebound = 0;
    const std::uint64_t done = device_.completed_value(rhi::QueueType::Graphics);
    for (auto& [key, c] : chains_) {
        if (!c.next.valid() || !c.submitted) continue;
        if (device_.submit_state(rhi::QueueType::Graphics, c.submitted) == rhi::SubmitState::Failed) {
            discard_next(c);
            retry_texture(key, c);
            continue;
        }
        if (c.submitted > done) continue;
        if (stream_pending_ && !tier_pending_ && (c.next_skip < c.skip ? c.next_skip < c.target : c.next_skip > c.target)) {
            discard_next(c);
            continue;
        }
        if (stream_pending_ && !tier_pending_ && ((c.next_skip < c.skip && c.next_skip < c.finest) ||
            (c.next_skip > c.skip && coarser(edge_at(c.full, c.next_skip), c.cut_edge)))) continue;
        if (c.readback.valid()) {
            c.read.ask(device_, c.readback);
            if (!c.read.ready(device_)) continue;
        }
        const auto it = descs_.find(key);
        const auto index = by_key_.find(key);
        if (it == descs_.end() || index == by_key_.end() || !device_.rebind_bindless(index->second, c.next)) {
            discard_next(c);
            retry_texture(key, c);
            continue;
        }
        const std::uint32_t layers = layers_of(c.full);
        if (c.readback.valid()) {
            // the read-back levels go to their files on a job; the buffer goes when it is done
            const std::uint32_t first = std::max(c.spilled, c.skip), count = c.next_skip - first;
            std::vector<std::string> paths;
            for (std::uint32_t m = first; m < c.next_skip; ++m) {
                paths.push_back(spill_path(c.serial, m));
                mip_stats_.read_back_bytes += c.level_bytes[m] * layers;
                mip_stats_.spilled_bytes += c.level_bytes[m] * layers;
            }
            const auto* base = static_cast<const std::uint8_t*>(device_.map(c.readback));
            const std::uint32_t bpb = rhi::format_bytes_per_block(c.full.format);
            c.writing = spill(key, [base, subs = std::move(c.readback_subs), paths = std::move(paths), bpb, count, layers] {
                SpillFiles files;
                for (std::uint32_t m = 0; m < count; ++m) {
                    std::vector<std::uint8_t> bytes;
                    for (std::uint32_t l = 0; l < layers && base != nullptr; ++l) {
                        const Sub& s = subs[static_cast<std::size_t>(l) * count + m];
                        for (std::uint32_t row = 0; row < s.height; ++row) {
                            const std::uint8_t* from = base + s.offset + static_cast<std::uint64_t>(row) * s.pitch;
                            bytes.insert(bytes.end(), from, from + static_cast<std::size_t>(s.width) * bpb);
                        }
                    }
                    files.emplace_back(paths[m], std::move(bytes));
                }
                return files;
            }, c.readback);
            c.readback = {};
            c.read.clear();
            c.spilled = c.next_skip;
        }
        if (stream_pending_ && !tier_pending_ && c.priority == 255) ++stream_stats_.visible_changes;
        finish_rebind(key, c);
        ++rebound;
    }
    tier_pending_ = false;
    mip_stats_.rebound += rebound;
    return rebound;
}

void TextureStore::stream_mips(std::span<const MipDemand> demands, std::uint64_t budget_bytes, std::uint32_t keep_frames) {
    const MipView view{0, demands, budget_bytes, keep_frames};
    stream_views({&view, 1});
}

void TextureStore::stream_views(std::span<const MipView> views) {
    const bool active = std::ranges::any_of(views, [](const auto& view) { return view.budget_bytes != 0; });
    if (coarsest_only_ || (!streaming_active() && !active)) return;
    JAGE_PROFILE_ZONE("texture-mip-stream", "renderer");
    streaming_ = active;
    if (streaming_) cancel_fine();
    auto& stats = stream_stats_;
    stats = {};
    for (const auto& view : views) stats.budget_bytes += view.budget_bytes;
    if (stream_sources_.empty()) {
        source_by_index_.clear();
        for (auto& [key, c] : chains_) {
            if (c.full.residency != rhi::BindlessResidency::Window || c.full.mips < 2) continue;
            if (c.index >= source_by_index_.size()) source_by_index_.resize(c.index + 1, UINT32_MAX);
            source_by_index_[c.index] = static_cast<std::uint32_t>(stream_sources_.size());
            stream_sources_.push_back({&key, &c, c.total_bytes, c.tail_bytes});
        }
        // the map under a tool's texture stays as fine as it would be drawn
        for (std::uint32_t i = 0; i < stream_sources_.size() && !covers_.empty(); ++i) {
            const Cover* const c = cover(*stream_sources_[i].key);
            if (c == nullptr) continue;
            if (c->index >= source_by_index_.size()) source_by_index_.resize(c->index + 1, UINT32_MAX);
            source_by_index_[c->index] = i;
        }
    }
    const auto source_at = [&](std::uint32_t index) {
        return index < source_by_index_.size() && source_by_index_[index] != UINT32_MAX ? &stream_sources_[source_by_index_[index]] : nullptr;
    };
    const auto wake = [&](std::uint32_t index, std::uint32_t pixels) {
        if (auto* source = source_at(index)) {
            source->chain->managed = true;
            if (pixels) source->at_tail = false;
        }
    };
    if (std::ranges::any_of(views, [](const auto& view) { return !view.demands.empty(); })) stream_cuts_.clear();
    for (const auto& view : views) for (const auto& demand : view.demands) {
        wake(demand.index, demand.pixels);
        if (!demand.cutout || demand.cutout == demand.index) continue;
        wake(demand.cutout, demand.pixels);
        stream_cuts_.push_back({demand.index, demand.cutout, nullptr, nullptr});
    }
    std::erase_if(stream_cuts_, [&](StreamCut& cut) {
        const auto* colour = source_at(cut.colour);
        const auto* mask = source_at(cut.mask);
        if (!colour || !mask || colour->chain->failed() || mask->chain->failed()) return true;
        cut.colour_chain = colour->chain;
        cut.mask_chain = mask->chain;
        cut.mask_chain->cuts = true;
        return false;
    });
    const auto limit_of = [&](const Chain& c) { return skip_at(mip_limit_, c.full); };

    const auto bytes = [](const Chain& c, std::uint32_t skip) {
        if (skip == c.skip) return c.live_bytes;
        if (skip == c.coarsest) return c.tail_bytes;
        if (skip == 0) return c.total_bytes;
        std::uint64_t total = 0;
        for (auto i = skip; i < c.full.mips; ++i) total += c.level_bytes[i];
        return total * layers_of(c.full);
    };
    stream_choices_.clear();
    for (auto& source : stream_sources_) {
        auto& c = *source.chain;
        if (c.source && !c.source->read && !fine_.contains(*source.key)) c.source.reset();
        if (!c.managed) continue;
        ++stats.chains;
        stats.minimum_bytes += source.tail_bytes;
        stats.full_bytes += source.full_bytes;
        if (c.retry && !fine_.contains(*source.key)) --c.retry;
        if (streaming_ && source.at_tail && !c.first_view && c.skip == c.coarsest && !c.reading && !c.next.valid()) continue;
        source.at_tail = false;
        c.wanted = streaming_ ? c.coarsest : limit_of(c);
        if (c.failed()) c.wanted = std::max(c.skip, c.wanted);
        c.largest = c.urgency = 0;
        std::erase_if(c.views, [&](const auto& old) {
            return std::ranges::none_of(views, [&](const auto& view) { return view.budget_bytes && view.camera == old.camera; });
        });
        stream_choices_.push_back({source.key, &c, static_cast<std::uint32_t>(stream_choices_.size())});
    }
    const auto sort_choices = [&] {
        std::sort(stream_choices_.begin(), stream_choices_.end(), [](const StreamChoice& a, const StreamChoice& b) {
            if (a.chain->priority != b.chain->priority) return a.chain->priority > b.chain->priority;
            if (a.chain->held_pixels != b.chain->held_pixels) return a.chain->held_pixels > b.chain->held_pixels;
            if (a.chain->cuts != b.chain->cuts) return a.chain->cuts;
            return a.order < b.order;
        });
    };
    for (const auto& view : views) {
        if (!view.budget_bytes) continue;
        const auto want = [&](std::uint32_t index, const MipDemand& demand) {
            auto* source = source_at(index);
            if (!source || !demand.pixels) return;
            auto& chain = *source->chain;
            chain.priority = std::max(chain.priority, demand.priority);
            chain.pixels = std::max(chain.pixels, demand.pixels);
        };
        for (const auto& demand : view.demands) {
            want(demand.index, demand);
            if (demand.cutout) want(demand.cutout, demand);
        }
        for (const auto& choice : stream_choices_) {
            auto& c = *choice.chain;
            auto at = std::ranges::find(c.views, view.camera, &Chain::View::camera);
            if (at == c.views.end()) at = c.views.insert(at, {view.camera, 0, 0, c.coarsest, c.coarsest});
            if (c.first_view) { c.pixels = std::max(c.full.width, c.full.height); c.priority = 255; }
            if (c.pixels >= at->pixels || !at->frames) {
                at->pixels = c.pixels;
                at->frames = view.keep_frames;
            } else --at->frames;
            c.held_pixels = at->pixels;
            c.pixels = 0;
            c.target = c.coarsest;
        }
        sort_choices();
        const auto budget_bytes = view.budget_bytes;
        std::uint64_t remaining = budget_bytes > stats.minimum_bytes ? budget_bytes - stats.minimum_bytes : 0;
        std::uint64_t visible = 0;
        for (const auto& choice : stream_choices_) {
            Chain& c = *choice.chain;
            const auto limit = c.failed() ? std::max(c.skip, limit_of(c)) : limit_of(c);
            const auto edge = std::max(c.full.width, c.full.height);
            while (c.target > limit && (edge >> c.target) < c.held_pixels) --c.target;
            if (c.priority == 255) visible += bytes(c, c.target) - c.tail_bytes;
        }
        // Apply the same mip bias to incoming textures so crossing the frustum does not change their detail.
        while (visible > remaining) {
            bool moved = false;
            // a cutout's alpha gives up a level only when its colour stays no finer than it
            for (const auto& cut : stream_cuts_) cut.mask_chain->cut_edge = 0;
            for (const auto& cut : stream_cuts_) {
                const Chain& colour = *cut.colour_chain;
                if (colour.target + 1 < colour.coarsest) cut.mask_chain->cut_edge = std::max(cut.mask_chain->cut_edge, edge_at(colour.full, colour.target + 1));
            }
            for (const auto& choice : stream_choices_) {
                Chain& c = *choice.chain;
                if (c.target == c.coarsest || coarser(edge_at(c.full, c.target + 1), c.cut_edge)) continue;
                if (c.priority == 255) visible -= c.level_bytes[c.target] * layers_of(c.full);
                ++c.target;
                moved = true;
            }
            if (!moved) break;
        }
        remaining -= std::min(visible, remaining);
        {
            for (const auto& choice : stream_choices_) {
                Chain& c = *choice.chain;
                if (c.priority == 255) continue;
                const auto extra = bytes(c, c.target) - c.tail_bytes;
                if (extra <= remaining) remaining -= extra;
                else c.target = c.coarsest;
            }
            // where the alpha found no room, its colour stays back with it
            for (bool moved = !stream_cuts_.empty(); moved;) {
                moved = false;
                for (const auto& cut : stream_cuts_) {
                    Chain& colour = *cut.colour_chain;
                    const Chain& mask = *cut.mask_chain;
                    if (mask.target <= limit_of(mask)) continue;
                    for (; colour.target < colour.coarsest && coarser(edge_at(mask.full, mask.target), edge_at(colour.full, colour.target)); moved = true) ++colour.target;
                }
            }
        }
        for (const auto& choice : stream_choices_) {
            auto& c = *choice.chain;
            auto& account = *std::ranges::find(c.views, view.camera, &Chain::View::camera);
            account.target = c.target;
            c.wanted = std::min(c.wanted, c.target);
            c.largest = std::max(c.largest, c.held_pixels);
            c.urgency = std::max(c.urgency, c.priority);
            c.priority = 0;
        }
    }
    for (const auto& choice : stream_choices_) {
        auto& c = *choice.chain;
        c.target = c.wanted;
        if (c.skip > c.target && !c.observers.empty() && !c.requested_detail) c.changed();
        c.requested_detail = c.skip > c.target;
        c.priority = c.urgency;
        c.held_pixels = c.largest;
        c.cut_edge = c.finest = 0;
    }
    sort_choices();
    // Never exchange a mask below the colour still bound, or a colour above its bound mask.
    for (const auto& cut : stream_cuts_) {
        Chain& colour = *cut.colour_chain;
        Chain& mask = *cut.mask_chain;
        if (colour.skip < colour.coarsest) mask.cut_edge = std::max(mask.cut_edge, edge_at(colour.full, colour.skip));
        if (mask.skip > limit_of(mask)) while (colour.finest < colour.coarsest && coarser(edge_at(mask.full, mask.skip), edge_at(colour.full, colour.finest))) ++colour.finest;
    }
    if (stream_pending_ && !tier_pending_) {
        const auto start = platform::thread_cpu_ns();
        for (const auto& choice : stream_choices_) {
            Chain& c = *choice.chain;
            if (!c.change && !c.next.valid()) continue;
            const bool wanted = c.next_skip < c.skip ? c.next_skip >= c.target : c.next_skip <= c.target;
            if (c.change) {
                auto& task = *c.change;
                task.wanted.store(wanted, std::memory_order_release);
                const LoaderThreads::Detail rank{c.priority, static_cast<double>(c.held_pixels)};
                if (task.rank.moved(rank)) {
                    task.rank = rank;
                    mip_loaders().rank(&task, rank);
                }
            } else if (!wanted && !c.submitted) discard_next(c);
        }
        mip_loaders().apply_ranks();
        (void)poll_changes();
        stats.rebound = commit_mip_limit();
        stats.preparation_ns += platform::thread_cpu_ns() - start;
    } else if (renderer_) renderer_->loader_threads().apply_ranks();
    mip_until_ = std::numeric_limits<std::int64_t>::max();
    // A view pays for its requested levels. A shared chain needs one physical reservation.
    std::vector<std::uint64_t> room;
    for (const auto& view : views) room.push_back(view.budget_bytes > stats.minimum_bytes ? view.budget_bytes - stats.minimum_bytes : 0);
    const auto debit = [](std::uint64_t& left, std::uint64_t amount) { left -= std::min(left, amount); };
    stats.resident_bytes = stats.minimum_bytes;
    std::erase_if(cancelled_, [](const auto& task) {
        return task->ended.load(std::memory_order_acquire) && task->made.ticket.ended();
    });
    for (const auto& task : cancelled_) stats.reserved_bytes += task->reserved;
    stream_pending_ = !cancelled_.empty();
    std::uint64_t growth = 0;
    const auto overlap = std::max(stats.minimum_bytes, stats.budget_bytes);
    for (const auto& choice : stream_choices_) {
        Chain& c = *choice.chain;
        if (c.failed()) c.target = std::max(c.target, c.skip);
        const bool moving = c.change || c.next.valid();
        if (!tier_pending_ && moving) stream_pending_ = true;
        const auto held = moving ? std::min(c.skip, c.next_skip) : c.skip;
        stats.resident_bytes += c.live_bytes - c.tail_bytes;
        growth += bytes(c, held) - c.live_bytes;
        if (moving) stats.reserved_bytes += bytes(c, c.next_skip);
        for (auto& account : c.views) {
            const auto v = std::ranges::find(views, account.camera, &MipView::camera) - views.begin();
            if (account.charged >= c.target) account.charged = account.target;
            account.charged = std::max(held, std::min(account.charged, account.target));
            debit(room[static_cast<std::size_t>(v)], bytes(c, account.charged) - c.tail_bytes);
        }
    }
    if (!tier_pending_ && jobs::started()) {
        const auto start = platform::thread_cpu_ns();
        LoaderThreads* threads = nullptr;
        std::uint64_t preparing = stats.reserved_bytes;
        const bool owner = device_.capabilities().binding == rhi::BindingModel::TextureSlots;
        for (const auto& choice : stream_choices_) {
            Chain& c = *choice.chain;
            if (c.skip == c.target || c.next.valid() || c.reading || c.retry || (c.writing && !c.writing->done()) || fine_.contains(*choice.key)) continue;
            const auto replacement = bytes(c, c.target);
            if (streaming_ && (replacement > overlap || stats.reserved_bytes > overlap - replacement)) continue;
            const auto extra = c.target < c.skip ? replacement - c.live_bytes : 0;
            if (extra && streaming_) {
                const auto charged = stats.resident_bytes + growth;
                if (charged >= stats.budget_bytes || extra > stats.budget_bytes - charged) continue;
                bool fits = true;
                for (const auto& account : c.views) {
                    if (account.target >= account.charged) continue;
                    const auto v = std::ranges::find(views, account.camera, &MipView::camera) - views.begin();
                    if (bytes(c, account.target) - bytes(c, account.charged) > room[static_cast<std::size_t>(v)]) fits = false;
                }
                if (!fits) continue;
            }
            if (owner && extra && preparing && !mip_loaders().room()->fits(preparing + extra)) continue;
            if (!threads) {
                threads = &mip_loaders();
                if (!threads->queue_width()) break;
            }
            stats.reserved_bytes += replacement;
            start_change(*choice.key, c, *threads, replacement);
            if (!c.change) { stats.reserved_bytes -= replacement; continue; }
            growth += extra;
            preparing += extra;
            stats.transfer_bytes += extra;
            stream_pending_ = true;
            for (auto& account : c.views) {
                if (account.target >= account.charged) continue;
                const auto v = std::ranges::find(views, account.camera, &MipView::camera) - views.begin();
                debit(room[static_cast<std::size_t>(v)], bytes(c, account.target) - bytes(c, account.charged));
                account.charged = account.target;
            }
        }
        stats.preparation_ns += platform::thread_cpu_ns() - start;
    }
    for (const auto& choice : stream_choices_) {
        Chain& c = *choice.chain;
        c.pixels = 0;
        c.priority = 0;
        c.cut_edge = 0;
        c.cuts = false;
        if (!c.retry && c.skip <= c.target) c.first_view = false;
        if (streaming_ && !c.held_pixels && !c.retry && c.skip == c.coarsest && !c.reading && !c.next.valid() && !tier_pending_)
            source_at(c.index)->at_tail = true;
        if (c.skip != c.target || c.change || c.next.valid() || c.retry) ++stats.pending;
        else if (!streaming_ && !tier_pending_ && !c.next.valid() && !c.reading) c.managed = false;
    }
    restoring_ = !streaming_ && (stats.pending != 0 || tier_pending_);
    core::counter("mip.resident", "renderer", static_cast<std::int64_t>(stats.resident_bytes));
    core::counter("mip.reserved", "renderer", static_cast<std::int64_t>(stats.reserved_bytes));
    core::counter("mip.pending", "renderer", stats.pending);
    core::counter("mip.transfer", "renderer", static_cast<std::int64_t>(stats.transfer_bytes));
}

void TextureStore::tick() {
    free_given_up();
    release_idle_region_buffers();
    std::erase_if(spill_jobs_, [this](SpillJob& j) {
        if (j.done && !j.done->done()) return false;
        if (j.buffer.valid()) device_.destroy(j.buffer);
        return true;
    });
}

TextureStore::MipLimitStats TextureStore::mip_limit_stats() const noexcept {
    MipLimitStats s = mip_stats_;
    s.chains = static_cast<std::uint32_t>(chains_.size());
    return s;
}

}  // namespace jage::renderer
