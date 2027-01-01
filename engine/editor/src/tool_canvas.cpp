// source: own, manual 14 "Tool canvas"
#include "jage/editor/tool_canvas.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstring>
#include <utility>

#include "jage/core/frame_thread.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/file.hpp"
#include "jage/renderer/load_room.hpp"
#include "jage/rhi/shader_code.hpp"
#include "jage/shaders/compiler.hpp"

namespace jage::editor {
namespace r = jage::rhi;
namespace {

constexpr std::uint32_t kTileLevels = 8;        // a tile's own levels below its first: one texel of the last is the whole tile
constexpr std::uint32_t kLevelsADispatch = 4, kGroupTexels = 16;
constexpr std::uint32_t kCopyOffset = 512;      // D3D12's placement of a texture's rows in a buffer
static_assert(ToolCanvas::kTile == 1u << kTileLevels);

struct Kind { r::Format format; std::uint32_t code; };  // tool_canvas.slang's format numbers
constexpr Kind kTexels[] = {
    {r::Format::R8Unorm, 0}, {r::Format::RG8Unorm, 1}, {r::Format::RGBA8Unorm, 2}, {r::Format::RGBA8Srgb, 3},
    {r::Format::R16Unorm, 4}, {r::Format::RGBA16Unorm, 5}, {r::Format::R16Float, 6}, {r::Format::RGBA16Float, 7},
};
constexpr std::uint32_t kUsage = r::TextureUsage::Sampled | r::TextureUsage::SampledLinear | r::TextureUsage::RenderTarget | r::TextureUsage::Bindless | r::TextureUsage::CopySource | r::TextureUsage::CopyDest;

struct LevelsPush {
    std::uint32_t source[4] = {};
    std::uint32_t made[kLevelsADispatch][4] = {};
    std::uint32_t format = 0, levels = 0, pad[2] = {};
};
static_assert(sizeof(LevelsPush) == 96, "LevelsPush matches tool_canvas.slang");

std::atomic<std::uint64_t> all_bytes{0};

constexpr std::uint32_t up(std::uint32_t value, std::uint32_t step) noexcept { return (value + step - 1) / step * step; }
constexpr std::uint32_t level_side(std::uint32_t side, std::uint32_t level) noexcept { return std::max(1u, side >> level); }
std::uint32_t chain(const ToolCanvas::Desc& d) noexcept { return static_cast<std::uint32_t>(std::bit_width(std::max(d.width, d.height))); }
// Texels of one level across the tiles from `first` to before `end` of a side.
std::uint32_t across(std::uint32_t first, std::uint32_t end, std::uint32_t side, std::uint32_t level) noexcept {
    const std::uint32_t from = (first * ToolCanvas::kTile) >> level, to = end * ToolCanvas::kTile >= side ? level_side(side, level) : (end * ToolCanvas::kTile) >> level;
    return to > from ? to - from : 0;
}

r::TextureDesc texture_desc(const ToolCanvas::Desc& d, std::size_t map) {
    r::TextureDesc t;
    t.width = d.width;
    t.height = d.height;
    t.mips = chain(d);
    t.format = d.maps[map].format;
    t.usage = kUsage;
    t.name = "tool-canvas";
    return t;
}

r::BindingKind kind_of(shaders::BindingKind k) {
    return k == shaders::BindingKind::PushConstant ? r::BindingKind::PushConstants : k == shaders::BindingKind::ConstantBuffer ? r::BindingKind::ConstantBuffer : r::BindingKind::StorageBuffer;
}

std::string mib(std::uint64_t bytes) { return std::to_string((bytes + (1u << 20) - 1) >> 20) + " MiB"; }

}  // namespace

struct ToolCanvas::Program {
    shaders::CompileResult code;
    std::vector<r::ShaderBinding> bindings;
    std::unique_ptr<r::ShaderObject> shader;
    r::PipelineHandle pipeline;
    std::uint32_t work = r::kNoParameterSlot;
    std::string error;
};

bool ToolCanvas::takes(r::Format format) noexcept { return std::ranges::any_of(kTexels, [&](const Kind& k) { return k.format == format; }); }

std::uint64_t ToolCanvas::held_bytes() noexcept { return all_bytes.load(std::memory_order_relaxed); }

ToolCanvas::Job ToolCanvas::tile_row(const Desc& desc, std::size_t map, Tile first, std::uint32_t count) {
    Job job{map, 0, first.x * kTile, first.y * kTile, {}, 0};
    const std::uint32_t texel = r::format_bytes_per_block(desc.maps[map].format);
    for (std::uint32_t level = 0; level < std::min(chain(desc), kTileLevels + 1); ++level) {
        Level l{job.bytes, 0, across(first.x, first.x + count, desc.width, level), across(first.y, first.y + 1, desc.height, level)};
        l.pitch = r::texture_copy_pitch(l.width * texel);
        job.bytes = up(job.bytes + l.pitch * l.height, kCopyOffset);
        job.levels.push_back(l);
    }
    return job;
}

ToolCanvas::Job ToolCanvas::upper_levels(const Desc& desc, std::size_t map) {
    Job job{map, kTileLevels, 0, 0, {}, 0};
    const std::uint32_t texel = r::format_bytes_per_block(desc.maps[map].format);
    for (std::uint32_t level = kTileLevels; level < chain(desc); ++level) {
        const Level l{job.bytes, r::texture_copy_pitch(level_side(desc.width, level) * texel), level_side(desc.width, level), level_side(desc.height, level)};
        job.bytes = up(job.bytes + l.pitch * l.height, kCopyOffset);
        job.levels.push_back(l);
    }
    return job;
}

// One row of tiles of every map: a stroke goes through it at once, more in several parts.
std::uint64_t ToolCanvas::work_bytes(const Desc& desc) {
    std::uint64_t rows = 0, upper = 0;
    for (std::size_t m = 0; m < desc.maps.size(); ++m) {
        rows += tile_row(desc, m, {}, (desc.width + kTile - 1) / kTile).bytes;
        upper += upper_levels(desc, m).bytes;
    }
    return std::max(rows, upper);
}

std::uint64_t ToolCanvas::needed_bytes(const Desc& desc) {
    std::uint64_t bytes = work_bytes(desc);
    for (std::size_t m = 0; m < desc.maps.size(); ++m) bytes += renderer::tool_texture_bytes(texture_desc(desc, m));
    return bytes;
}

ToolCanvas::ToolCanvas(r::Device& device, Desc desc) : device_(device), desc_(std::move(desc)), program_(std::make_unique<Program>()), places_(device) {}

std::unique_ptr<ToolCanvas> ToolCanvas::create(r::Device& device, Desc desc, std::string& error) {
    std::unique_ptr<ToolCanvas> canvas(new ToolCanvas(device, std::move(desc)));
    return canvas->make(error) ? std::move(canvas) : nullptr;
}

ToolCanvas::~ToolCanvas() {
    places_.let_go();
    if (build_.pending()) {
        const core::LoadWait wait("the program of a tool's canvas");
        build_.wait();
    }
    if (program_->pipeline.valid()) device_.destroy(program_->pipeline);
    for (const Recording& l : lists_) device_.destroy_command_list(l.list);
    for (const Asked& a : asked_) device_.destroy(a.buffer);
    for (const Shown& m : maps_) device_.destroy(m.texture);
    if (work_.valid()) device_.destroy(work_);
    core::counter("tool-canvas-bytes", "editor", static_cast<std::int64_t>(all_bytes.fetch_sub(bytes_, std::memory_order_relaxed) - bytes_));
}

bool ToolCanvas::make(std::string& error) {
    const r::Capabilities& caps = device_.capabilities();
    const std::string size = std::to_string(desc_.width) + " x " + std::to_string(desc_.height);
    if (desc_.maps.empty() || desc_.width == 0 || desc_.height == 0) { error = "a canvas has a size and at least one map"; return false; }
    if (!caps.compute) { error = "a canvas needs a graphics card that runs compute programs"; return false; }
    if (std::max(desc_.width, desc_.height) > caps.max_texture_size) { error = "a canvas of " + size + " is larger than this graphics card takes, " + std::to_string(caps.max_texture_size); return false; }
    for (const Map& m : desc_.maps)
        if (!takes(m.format) || !device_.supports_format(m.format, kUsage)) { error = "a canvas cannot be drawn in " + std::string(r::format_name(m.format)) + " on this graphics card"; return false; }
    if (!desc_.free) desc_.free = renderer::free_beside(device_);
    const std::uint64_t needs = needed_bytes(desc_);
    if (const auto free = desc_.free(); free && needs > *free) { error = "a canvas of " + size + " needs " + mib(needs) + " and " + mib(*free) + " are free: take a smaller size or close something"; return false; }
    mips_ = chain(desc_);
    work_size_ = work_bytes(desc_);
    if (work_size_ > caps.max_storage_range) { error = "a canvas of " + size + " is larger than this graphics card takes"; return false; }
    r::BufferDesc work;
    work.size = work_size_;
    work.usage = r::BufferUsage::Storage | r::BufferUsage::CopySource | r::BufferUsage::CopyDest;
    work.name = "tool-canvas-levels";
    work.may_fail = true;
    work_ = device_.create_buffer(work);
    bool made = work_.valid();
    for (std::size_t m = 0; made && m < desc_.maps.size(); ++m) {
        const r::TextureHandle texture = device_.create_texture(texture_desc(desc_, m));
        made = texture.valid();
        if (made) maps_.push_back({texture, r::format_bytes_per_block(desc_.maps[m].format), std::ranges::find(kTexels, desc_.maps[m].format, &Kind::format)->code});
    }
    if (!made) { error = "the graphics card has no room for a canvas of " + size; return false; }
    bytes_ = needs;
    core::counter("tool-canvas-bytes", "editor", static_cast<std::int64_t>(all_bytes.fetch_add(bytes_, std::memory_order_relaxed) + bytes_));
    if (!clear(error)) return false;
    if (!build_.start_on_worker([this] { make_program(); })) make_program();
    return true;
}

void ToolCanvas::make_program() {
    Program& p = *program_;
    shaders::CompileRequest req;
    req.site = "tool_canvas.cpp";
    req.source_path = platform::join(shaders::editor_shader_directory(), "tool_canvas.slang");
    req.search_paths.push_back(shaders::editor_shader_directory());
    req.entry = "csLevels";
    req.stage = shaders::Stage::Compute;
    req.target = r::shader_target(device_);
    p.code = shaders::compile(req);
    if (!p.code.ok) { p.error = "tool_canvas.slang: " + p.code.diagnostics; return; }
    for (const shaders::Binding& b : p.code.bindings) {
        p.bindings.push_back(r::ShaderBinding{b.name, kind_of(b.kind), b.set, b.slot, b.size, b.writable, b.texture});
        if (b.name == "gWork") p.work = b.slot;
    }
    r::ShaderDesc sd;
    sd.stage = r::ShaderStage::Compute;
    sd.code = p.code.code;
    sd.entry = shaders::entry_function_name(req.entry);
    sd.bindings = p.bindings;
    std::ranges::copy_n(p.code.threadgroup.begin(), static_cast<std::ptrdiff_t>(std::min<std::size_t>(3, p.code.threadgroup.size())), sd.threadgroup);
    sd.code_hash = p.code.key;
    sd.name = "tool-canvas";
    p.shader = device_.create_shader(sd);
    if (p.shader != nullptr) p.pipeline = device_.create_compute_pipeline({p.shader.get(), "tool-canvas"});
    if (!p.pipeline.valid()) p.error = "the graphics card refused tool_canvas.slang";
}

ToolCanvas::Recording& ToolCanvas::next_list() {
    const std::uint64_t done = device_.completed_value(r::QueueType::Graphics);
    const auto idle = std::ranges::find_if(lists_, [&](const Recording& l) { return l.value <= done; });
    if (idle != lists_.end()) return *idle;
    return lists_.emplace_back(Recording{device_.create_command_list(r::QueueType::Graphics, "tool-canvas"), 0});
}

bool ToolCanvas::submit(Recording& recording, std::string& error) {
    recording.list->end();
    r::CommandList* const lists[] = {recording.list};
    if (device_.try_submit(r::QueueType::Graphics, lists, recording.value)) {
        // a picture reads the maps through the bindless tables, and not every device orders that behind this list by itself
        device_.queue_wait(r::QueueType::Graphics, r::QueueType::Graphics, recording.value);
        return true;
    }
    recording.value = 0;
    error = "the graphics card took no work";
    return false;
}

bool ToolCanvas::clear(std::string& error) {
    Recording& recording = next_list();
    r::CommandList& list = *recording.list;
    list.begin();
    for (std::size_t m = 0; m < maps_.size(); ++m) {
        const r::TextureBarrier to[] = {{maps_[m].texture, r::ResourceState::Undefined, r::ResourceState::RenderTarget}};
        list.barrier(to, {});
        for (std::uint32_t level = 0; level < mips_; ++level) {
            r::RenderPassDesc pass;
            pass.name = "tool-canvas-clear";
            pass.color_count = 1;
            pass.colors[0].texture = maps_[m].texture;
            pass.colors[0].mip = level;
            std::ranges::copy(desc_.maps[m].clear, pass.colors[0].clear);
            list.begin_render_pass(pass);
            list.end_render_pass();
        }
        const r::TextureBarrier back[] = {{maps_[m].texture, r::ResourceState::RenderTarget, r::ResourceState::ShaderRead}};
        list.barrier(back, {});
    }
    return submit(recording, error);
}

r::Rect ToolCanvas::texels(Tile tile) const noexcept {
    return {static_cast<std::int32_t>(tile.x * kTile), static_cast<std::int32_t>(tile.y * kTile), across(tile.x, tile.x + 1, desc_.width, 0), across(tile.y, tile.y + 1, desc_.height, 0)};
}

std::vector<ToolCanvas::Tile> ToolCanvas::tiles(const r::Rect& texels) const {
    const auto clipped = [](std::int64_t at, std::uint32_t side) { return static_cast<std::uint32_t>(std::clamp<std::int64_t>(at, 0, side)); };
    const std::uint32_t x0 = clipped(texels.x, desc_.width), x1 = clipped(std::int64_t{texels.x} + texels.width, desc_.width);
    const std::uint32_t y0 = clipped(texels.y, desc_.height), y1 = clipped(std::int64_t{texels.y} + texels.height, desc_.height);
    std::vector<Tile> out;
    if (x1 <= x0 || y1 <= y0) return out;
    for (std::uint32_t y = y0 / kTile; y <= (y1 - 1) / kTile; ++y)
        for (std::uint32_t x = x0 / kTile; x <= (x1 - 1) / kTile; ++x) out.push_back({x, y});
    return out;
}

std::vector<ToolCanvas::Tile> ToolCanvas::all_tiles() const { return tiles({0, 0, desc_.width, desc_.height}); }

bool ToolCanvas::sorted_tiles(std::span<const Tile> tiles, std::vector<Tile>& out, std::string& error) const {
    out.assign(tiles.begin(), tiles.end());
    std::ranges::sort(out, {}, [](const Tile& t) { return std::pair(t.y, t.x); });
    out.erase(std::ranges::unique(out).begin(), out.end());
    const std::uint32_t across_x = (desc_.width + kTile - 1) / kTile, across_y = (desc_.height + kTile - 1) / kTile;
    const auto beyond = std::ranges::find_if(out, [&](const Tile& t) { return t.x >= across_x || t.y >= across_y; });
    if (beyond == out.end()) return true;
    error = "the canvas has no tile " + std::to_string(beyond->x) + ", " + std::to_string(beyond->y);
    return false;
}

void ToolCanvas::record_jobs(r::CommandList& list, std::span<Job> jobs) {
    std::uint32_t base = 0;
    for (Job& job : jobs) {
        for (Level& l : job.levels) l.offset += base;
        base += job.bytes;
    }
    const auto region = [](const Job& job, std::size_t i) {
        const Level& l = job.levels[i];
        return r::TextureRegion{job.first + static_cast<std::uint32_t>(i), 0, job.x >> i, job.y >> i, 0, l.width, l.height, 1};
    };
    const auto turn = [&](r::ResourceState before, r::ResourceState after) {
        const r::BufferBarrier b[] = {{work_, before, after}};
        list.barrier({}, b);
    };
    turn(r::ResourceState::Common, r::ResourceState::CopyDest);
    for (const Job& job : jobs) list.copy_texture_to_buffer(maps_[job.map].texture, region(job, 0), work_, job.levels[0].offset, job.levels[0].pitch);
    turn(r::ResourceState::CopyDest, r::ResourceState::ShaderWrite);
    std::size_t deepest = 0;
    for (const Job& job : jobs) deepest = std::max(deepest, job.levels.size() - 1);
    for (std::size_t from = 0; from < deepest; from += kLevelsADispatch) {
        if (from > 0) turn(r::ResourceState::ShaderWrite, r::ResourceState::ShaderWrite);
        list.begin_compute_pass({.name = "tool-canvas-levels", .timestamps = {}});
        list.set_pipeline(program_->pipeline);
        list.set_parameter_buffer(r::BindingKind::StorageBuffer, program_->work, work_, 0);
        for (const Job& job : jobs) {
            if (from + 1 >= job.levels.size()) continue;
            const Level& source = job.levels[from];
            if (job.levels[from + 1].width == 0 || job.levels[from + 1].height == 0) continue;
            LevelsPush push;
            const auto put = [](std::uint32_t (&to)[4], const Level& l) { to[0] = l.offset; to[1] = l.pitch; to[2] = l.width; to[3] = l.height; };
            put(push.source, source);
            push.format = maps_[job.map].code;
            push.levels = static_cast<std::uint32_t>(std::min<std::size_t>(kLevelsADispatch, job.levels.size() - 1 - from));
            for (std::uint32_t i = 0; i < push.levels; ++i) put(push.made[i], job.levels[from + 1 + i]);
            list.push_constants({reinterpret_cast<const std::uint8_t*>(&push), sizeof push});
            list.dispatch((source.width + kGroupTexels - 1) / kGroupTexels, (source.height + kGroupTexels - 1) / kGroupTexels, 1);
        }
        list.end_compute_pass();
    }
    turn(r::ResourceState::ShaderWrite, r::ResourceState::CopySource);
    for (const Job& job : jobs)
        for (std::size_t i = 1; i < job.levels.size(); ++i)
            if (job.levels[i].width != 0 && job.levels[i].height != 0) list.copy_buffer_to_texture(work_, job.levels[i].offset, job.levels[i].pitch, maps_[job.map].texture, region(job, i));
    turn(r::ResourceState::CopySource, r::ResourceState::Common);
}

// Level 0 comes in as a render target and the others shader readable; all of them go out shader readable.
void ToolCanvas::record_mips(r::CommandList& list, std::span<const Tile> tiles) {
    using State = r::ResourceState;
    std::vector<r::TextureBarrier> turns;
    const auto turn = [&](std::uint32_t first, std::uint32_t count, State before, State after) {
        for (const Shown& m : maps_) turns.push_back({m.texture, before, after, {first, count}});
    };
    const auto flush = [&] { list.barrier(turns, {}); turns.clear(); };
    if (mips_ == 1) { turn(0, 1, State::RenderTarget, State::ShaderRead); flush(); return; }
    turn(0, 1, State::RenderTarget, State::CopySource);
    turn(1, mips_ - 1, State::ShaderRead, State::CopyDest);
    flush();
    std::vector<Job> jobs;
    std::uint64_t held = 0;
    for (std::size_t m = 0; m < maps_.size(); ++m)
        for (std::size_t i = 0; i < tiles.size();) {
            std::uint32_t count = 1;
            while (i + count < tiles.size() && tiles[i + count] == Tile{tiles[i].x + count, tiles[i].y}) ++count;
            Job job = tile_row(desc_, m, tiles[i], count);
            i += count;
            if (held + job.bytes > work_size_) { record_jobs(list, jobs); jobs.clear(); held = 0; }
            held += job.bytes;
            jobs.push_back(std::move(job));
        }
    record_jobs(list, jobs);
    const bool upper = mips_ > kTileLevels + 1;
    if (upper) {
        // above the tiles a texel covers several of them, and a whole level is a few texels
        turn(kTileLevels, 1, State::CopyDest, State::CopySource);
        flush();
        jobs.clear();
        for (std::size_t m = 0; m < maps_.size(); ++m) jobs.push_back(upper_levels(desc_, m));
        record_jobs(list, jobs);
        turn(kTileLevels, 1, State::CopySource, State::ShaderRead);
        turn(kTileLevels + 1, mips_ - kTileLevels - 1, State::CopyDest, State::ShaderRead);
    }
    turn(0, 1, State::CopySource, State::ShaderRead);
    turn(1, upper ? kTileLevels - 1 : mips_ - 1, State::CopyDest, State::ShaderRead);
    flush();
}

bool ToolCanvas::draw(std::span<const Tile> tiles, const Pass& pass, std::string& error) {
    JAGE_PROFILE_ZONE("tool-canvas-draw", "editor");
    std::vector<Tile> touched;
    if (!sorted_tiles(tiles, touched, error)) return false;
    if (touched.empty()) return true;
    if (!ready()) {
        const core::LoadWait wait("the program of a tool's canvas");
        build_.finish();
    }
    if (!program_->error.empty()) { error = program_->error; return false; }
    Recording& recording = next_list();
    r::CommandList& list = *recording.list;
    list.begin();
    std::vector<r::TextureBarrier> targets;
    for (const Shown& m : maps_) targets.push_back({m.texture, r::ResourceState::ShaderRead, r::ResourceState::RenderTarget, {0, 1}});
    list.barrier(targets, {});
    pass(list, touched);
    record_mips(list, touched);
    if (!submit(recording, error)) return false;
    core::counter("tool-canvas-tiles", "editor", static_cast<std::int64_t>(touched.size() * maps_.size()));
    if (shown_) { places_.drawn(); return true; }
    std::vector<renderer::ToolTextures::Shown> shown;
    for (std::size_t m = 0; m < maps_.size(); ++m) if (desc_.maps[m].place.valid()) shown.push_back({desc_.maps[m].place, maps_[m].texture});
    shown_ = places_.show(shown, error);
    return shown_;
}

std::uint64_t ToolCanvas::read(std::span<const Tile> tiles, std::string& error) {
    std::vector<Tile> wanted;
    if (!sorted_tiles(tiles, wanted, error)) return 0;
    if (wanted.empty()) { error = "no tile to read"; return 0; }
    Asked asked;
    std::uint64_t size = 0;
    for (std::size_t m = 0; m < maps_.size(); ++m)
        for (const Tile& t : wanted) {
            const r::Rect rect = texels(t);
            const Level l{0, r::texture_copy_pitch(rect.width * maps_[m].texel_bytes), rect.width, rect.height};
            asked.texels.push_back({m, t, rect.width, rect.height, {}});
            asked.places.push_back(l);
            size += up(l.pitch * l.height, kCopyOffset);
        }
    if (const auto free = desc_.free(); free && size > *free) { error = "reading the canvas back needs " + mib(size) + " and " + mib(*free) + " are free: read fewer tiles at once"; return 0; }
    r::BufferDesc buffer;
    buffer.size = size;
    buffer.usage = r::BufferUsage::CopyDest;
    buffer.memory = r::MemoryKind::Readback;
    buffer.name = "tool-canvas-reading";
    buffer.may_fail = true;
    asked.buffer = device_.create_buffer(buffer);
    if (!asked.buffer.valid()) { error = "no room to read the canvas back: read fewer tiles at once"; return 0; }
    Recording& recording = next_list();
    r::CommandList& list = *recording.list;
    list.begin();
    std::vector<r::TextureBarrier> turns;
    for (const Shown& m : maps_) turns.push_back({m.texture, r::ResourceState::ShaderRead, r::ResourceState::CopySource, {0, 1}});
    list.barrier(turns, {});
    std::uint64_t offset = 0;
    for (std::size_t i = 0; i < asked.texels.size(); ++i) {
        const Texels& t = asked.texels[i];
        const Level& l = asked.places[i];
        list.copy_texture_to_buffer(maps_[t.map].texture, {0, 0, t.tile.x * kTile, t.tile.y * kTile, 0, l.width, l.height, 1}, asked.buffer, offset, l.pitch);
        offset += up(l.pitch * l.height, kCopyOffset);
    }
    for (r::TextureBarrier& b : turns) std::swap(b.before, b.after);
    list.barrier(turns, {});
    if (!submit(recording, error)) { device_.destroy(asked.buffer); return 0; }
    asked.value = recording.value;
    asked.ticket = device_.request_readback(asked.buffer);
    asked.number = ++readings_;
    asked_.push_back(std::move(asked));
    return readings_;
}

ToolCanvas::Reading ToolCanvas::take(std::uint64_t reading, std::vector<Texels>& out) {
    const auto at = std::ranges::find(asked_, reading, &Asked::number);
    if (at == asked_.end()) return Reading::Failed;
    const r::SubmitState state = device_.submit_state(r::QueueType::Graphics, at->value);
    if (state == r::SubmitState::Pending || (state == r::SubmitState::Done && !device_.readback_ready(at->ticket))) return Reading::Waits;
    Asked asked = std::move(*at);
    asked_.erase(at);
    const auto* const from = state == r::SubmitState::Done ? static_cast<const std::uint8_t*>(device_.map(asked.buffer)) : nullptr;
    std::uint64_t offset = 0;
    for (std::size_t i = 0; from != nullptr && i < asked.texels.size(); ++i) {
        const Level& l = asked.places[i];
        const std::size_t row = std::size_t{l.width} * maps_[asked.texels[i].map].texel_bytes;
        asked.texels[i].bytes.resize(row * l.height);
        for (std::uint32_t y = 0; y < l.height; ++y) std::memcpy(asked.texels[i].bytes.data() + y * row, from + offset + std::uint64_t{y} * l.pitch, row);
        offset += up(l.pitch * l.height, kCopyOffset);
    }
    if (from != nullptr) device_.unmap(asked.buffer);
    device_.destroy(asked.buffer);
    if (from == nullptr) return Reading::Failed;
    out = std::move(asked.texels);
    return Reading::Done;
}

}  // namespace jage::editor
