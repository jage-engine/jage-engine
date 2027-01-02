// The shader objects and pipelines a run made, as a list another start makes again before its first frame (manual 26, "Loading screen").
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/frame_thread.hpp"
#include "jage/core/hash.hpp"
#include "jage/platform/process.hpp"
#include "jage/platform/thread.hpp"
#include "jage/rhi/pipeline_recording.hpp"
#include "jage/rhi/rhi.hpp"
#include "jage/shaders/compiler.hpp"
#include "device_base.hpp"

namespace jage::rhi {
namespace {

constexpr std::string_view kMagic = "SFPIPE04";
constexpr std::uint8_t kShader = 'S', kGraphics = 'G', kCompute = 'C', kFeature = 'F', kTier = 'T';
constexpr std::size_t kMaxCaptureOutputs = 64;
using Record = std::vector<std::uint8_t>;  // a tag and what it describes, little-endian

struct Writer {
    Record out;
    void u8(std::uint64_t v) { out.push_back(static_cast<std::uint8_t>(v)); }
    void u32(std::uint64_t v) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
    void u64(std::uint64_t v) { for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i))); }
    void f32(float v) { std::uint32_t bits = 0; std::memcpy(&bits, &v, sizeof bits); u32(bits); }
    void str(std::string_view s) { u32(s.size()); out.insert(out.end(), s.begin(), s.end()); }
};

struct Reader {
    std::span<const std::uint8_t> in;
    std::size_t at = 0;
    bool ok = true;
    std::uint64_t take(std::size_t bytes) {
        if (!ok || in.size() - at < bytes) { ok = false; return 0; }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < bytes; ++i) v |= static_cast<std::uint64_t>(in[at + i]) << (8 * i);
        at += bytes;
        return v;
    }
    void skip(std::size_t bytes) {
        if (!ok || in.size() - at < bytes) { ok = false; return; }
        at += bytes;
    }
    std::uint8_t u8() { return static_cast<std::uint8_t>(take(1)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(take(4)); }
    std::uint64_t u64() { return take(8); }
    float f32() { const std::uint32_t bits = u32(); float v = 0; std::memcpy(&v, &bits, sizeof v); return v; }
    std::string_view view() {
        const std::uint32_t n = u32();
        if (!ok || in.size() - at < n) { ok = false; return {}; }
        std::string_view s(reinterpret_cast<const char*>(in.data() + at), n);
        at += n;
        return s;
    }
    std::string str() { return std::string(view()); }
};

// sorted: the list is the same whatever order the threads of a run made its objects in
struct Recorder {
    std::mutex mutex;
    std::condition_variable finished;
    struct Maker { std::uint64_t thread; const void* owner; };
    std::map<Record, Maker> making;
    std::set<Record> records;
    std::set<std::uint64_t> made;  // the graphics pipelines among them a device made or found proven, by record_hash
    std::map<Record, std::string> groups;  // the group a record was first kept in, where one was set
};
Recorder& recorder() {
    static Recorder* const r = new Recorder;
    return *r;
}
std::atomic<bool> g_recording{false};
std::atomic<bool> g_boot{false};
std::mutex g_view_mutex;
std::atomic<PipelineRecording*> g_view{nullptr};
constinit thread_local std::string_view t_group;

// A replay owns the record through keep_ahead, including its own nested device create.
bool begin_pipeline(const Record& record, const void* owner, bool replay) {
    if (!g_boot.load() || core::on_frame_thread()) return true;
    Recorder& r = recorder();
    const std::uint64_t me = platform::current_thread_id();
    std::unique_lock lock(r.mutex);
    while (g_boot.load()) {
        const auto it = r.making.find(record);
        if (it == r.making.end()) {
            if (replay && r.records.contains(record)) return false;
            r.making.emplace(record, Recorder::Maker{me, owner});
            break;
        }
        if (it->second.thread == me) break;
        const core::LoadWait wait("a pipeline being made at boot");
        r.finished.wait(lock);
    }
    return true;
}

void finish_pipeline(Recorder& r, const Record& record, const void* owner) {
    const auto it = r.making.find(record);
    if (it == r.making.end() || it->second.owner != owner) return;
    r.making.erase(it);
    r.finished.notify_all();
}

void keep(Record&& record, const CompiledObject* pipeline = nullptr, bool made = true) {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    if (pipeline && !r.making.empty()) finish_pipeline(r, record, pipeline);
    if (!made) return;
    const auto [at, added] = r.records.insert(std::move(record));
    if (added && !t_group.empty()) r.groups.emplace(*at, std::string(t_group));
}

// the journal of what was made while noting, in the order it was made
struct Journal {
    std::mutex mutex;
    std::vector<NotedObject> objects;
};
Journal& journal() {
    static Journal* const j = new Journal;
    return *j;
}
std::atomic<bool> g_noting{false};
constinit thread_local std::string_view t_cause;

std::string object_name(std::string_view name, std::string_view entry) {
    std::string s(name.empty() ? std::string_view("(unnamed)") : name);
    if (!entry.empty() && entry != "main") s += " " + std::string(entry);
    return s;
}
}  // namespace

void note_object(std::string_view kind, std::string_view name, std::span<const std::uint64_t> keys) {
    if (!g_noting.load(std::memory_order_relaxed)) return;
    NotedObject o{std::string(kind), std::string(name), std::string(t_cause), {keys.begin(), keys.end()}, platform::current_thread_id()};
    Journal& j = journal();
    const std::lock_guard lock(j.mutex);
    if (j.objects.size() < kMaxNotedObjects) j.objects.push_back(std::move(o));
}
void note_objects(bool on) noexcept { g_noting.store(on, std::memory_order_relaxed); }
std::vector<NotedObject> take_noted_objects() {
    Journal& j = journal();
    const std::lock_guard lock(j.mutex);
    std::vector<NotedObject> out;
    out.swap(j.objects);
    return out;
}
ObjectCause::ObjectCause(std::string_view what) noexcept : previous_(t_cause) { t_cause = what; }
ObjectCause::~ObjectCause() { t_cause = previous_; }
std::string_view object_cause() noexcept { return t_cause; }

namespace {
void note_shader(const ShaderDesc& d) {
    const std::uint64_t key = d.code_hash;
    note_object("shader", object_name(d.name, d.entry), std::span<const std::uint64_t>(&key, d.code_hash != 0 ? 1 : 0));
}
void note_pipeline(std::string_view kind, std::string_view name, const ShaderObject* a, const ShaderObject* b) {
    std::uint64_t keys[2] = {};
    std::size_t n = 0;
    for (const ShaderObject* s : {a, b})
        if (s != nullptr) keys[n++] = s->code_hash();
    note_object(kind, object_name(name, {}), std::span<const std::uint64_t>(keys, n));
}

std::vector<std::uint8_t> write_list(const std::set<Record>& records) {
    Writer w;
    w.out.assign(kMagic.begin(), kMagic.end());
    for (const Record& r : records) {
        w.u32(r.size());
        w.out.insert(w.out.end(), r.begin(), r.end());
    }
    return std::move(w.out);
}

}  // namespace

bool is_pipeline_list(std::span<const std::uint8_t> bytes) noexcept { return bytes.size() >= kMagic.size() && std::memcmp(bytes.data(), kMagic.data(), kMagic.size()) == 0; }
std::string_view pipeline_list_format() noexcept { return kMagic; }
std::string pipeline_list_format_of(std::span<const std::uint8_t> bytes) {
    constexpr std::string_view kFamily = "SFPIPE";
    if (bytes.size() < kMagic.size() || std::memcmp(bytes.data(), kFamily.data(), kFamily.size()) != 0) return {};
    return std::string(reinterpret_cast<const char*>(bytes.data()), kMagic.size());
}

std::string pipeline_key_hex(std::uint64_t key) {
    char hex[24];
    std::snprintf(hex, sizeof hex, "%016llx", static_cast<unsigned long long>(key));
    return hex;
}

namespace {
// the records of a list; one that does not read ends it
void read_list(std::span<const std::uint8_t> list, std::set<Record>& records) {
    if (!is_pipeline_list(list)) {
        // a list another engine build wrote (a user cache, a packed list): its pipelines are made on first use instead
        if (const std::string format = pipeline_list_format_of(list); !format.empty())
            core::emit(core::Severity::Info, "rhi", "a pipeline list in the format " + format + " is ignored: this engine reads " + std::string(kMagic));
        return;
    }
    Reader r{list, kMagic.size()};
    while (r.at < list.size()) {
        const std::uint32_t size = r.u32();
        if (!r.ok || size == 0 || list.size() - r.at < size) return;
        records.emplace(list.begin() + static_cast<std::ptrdiff_t>(r.at), list.begin() + static_cast<std::ptrdiff_t>(r.at + size));
        r.at += size;
    }
}

}  // namespace

namespace {
Record graphics_record(const GraphicsPipelineDesc& d) {
    Writer w;
    w.u8(kGraphics);
    w.u64(d.vertex->code_hash());
    w.u64(d.fragment != nullptr ? d.fragment->code_hash() : 0);
    w.u32(d.attributes.size());
    for (const VertexAttribute& a : d.attributes) {
        w.u32(a.location);
        w.u8(static_cast<std::uint64_t>(a.format));
        w.u32(a.offset);
        w.u32(a.buffer);
        w.str(a.semantic);
        w.u32(a.semantic_index);
    }
    w.u32(d.vertex_buffers.size());
    for (const VertexBufferLayout& l : d.vertex_buffers) {
        w.u32(l.stride);
        w.u8(l.per_instance ? 1 : 0);
        w.u8(l.constant ? 1 : 0);
    }
    w.u8(static_cast<std::uint64_t>(d.topology));
    w.u8(static_cast<std::uint64_t>(d.raster.cull));
    w.u8(static_cast<std::uint64_t>(d.raster.front));
    w.u8(d.raster.wireframe ? 1 : 0);
    w.f32(d.raster.depth_bias);
    w.f32(d.raster.slope_bias);
    w.u8(d.depth.test ? 1 : 0);
    w.u8(d.depth.write ? 1 : 0);
    w.u8(static_cast<std::uint64_t>(d.depth.compare));
    w.u8(d.depth.stencil.enabled ? 1 : 0);
    w.u8(static_cast<std::uint64_t>(d.depth.stencil.compare));
    w.u8(static_cast<std::uint64_t>(d.depth.stencil.fail));
    w.u8(static_cast<std::uint64_t>(d.depth.stencil.depth_fail));
    w.u8(static_cast<std::uint64_t>(d.depth.stencil.pass));
    w.u8(d.depth.stencil.read_mask);
    w.u8(d.depth.stencil.write_mask);
    w.u32(d.color_count);
    for (std::uint32_t i = 0; i < d.color_count; ++i) {
        const BlendState& b = d.blend[i];
        w.u8(static_cast<std::uint64_t>(d.color_formats[i]));
        w.u8(b.enabled ? 1 : 0);
        for (const BlendFactor f : {b.src_color, b.dst_color, b.src_alpha, b.dst_alpha}) w.u8(static_cast<std::uint64_t>(f));
        w.u8(static_cast<std::uint64_t>(b.color_op));
        w.u8(static_cast<std::uint64_t>(b.alpha_op));
        w.u8(b.write_mask);
    }
    w.u8(static_cast<std::uint64_t>(d.depth_format));
    w.u32(d.samples);
    w.u8(d.alpha_to_coverage ? 1 : 0);
    w.u32(d.capture_outputs.size());
    for (const std::string_view output : d.capture_outputs) w.str(output);
    return std::move(w.out);
}
Record compute_record(const ComputePipelineDesc& d) {
    Writer w;
    w.u8(kCompute);
    w.u64(d.compute->code_hash());
    return std::move(w.out);
}

std::uint64_t record_hash(const Record& r) { return core::xxh64(r.data(), r.size()); }

// every pipeline a LazyPipeline described, made or not
struct Described {
    std::mutex mutex;
    std::set<Record> records;
    std::map<Record, std::string> groups;  // the group its LazyPipeline was described in, where one was set
    std::map<std::pair<const Device*, std::uint64_t>, std::uint32_t> made;  // the LazyPipelines of a device that hold theirs, by record hash
};
Described& described() {
    static Described* const d = new Described;  // a static's pipeline is given back after the statics of functions
    return *d;
}
bool recordable(const GraphicsPipelineDesc& d) {
    return d.vertex != nullptr && d.vertex->code_hash() != 0 && d.color_count <= kMaxColorTargets && d.capture_outputs.size() <= kMaxCaptureOutputs && (d.fragment == nullptr || d.fragment->code_hash() != 0);
}
std::uint64_t keep_described(Record record) {
    const std::uint64_t hash = record_hash(record);
    Described& d = described();
    const std::lock_guard lock(d.mutex);
    if (!t_group.empty()) d.groups.insert_or_assign(record, std::string(t_group));
    d.records.insert(std::move(record));
    return hash;
}
Record feature_record(std::string_view name) {
    Writer w;
    w.u8(kFeature);
    w.str(name);
    return std::move(w.out);
}
// a quality tier and the hashes of the pipeline records its runs made, in order
Record tier_record(std::string_view tier, const std::set<std::uint64_t>& pipelines) {
    Writer w;
    w.u8(kTier);
    w.str(tier);
    for (const std::uint64_t hash : pipelines) w.u64(hash);
    return std::move(w.out);
}
std::string_view read_tier(const Record& rec, std::set<std::uint64_t>& pipelines) {
    Reader r{rec, 1};
    const std::string_view tier = r.view();
    for (std::uint64_t hash = r.u64(); r.ok; hash = r.u64()) pipelines.insert(hash);
    return tier;
}
bool is_pipeline(const Record& rec) noexcept { return rec[0] == kGraphics || rec[0] == kCompute; }
std::vector<std::uint8_t> write_without(const std::set<Record>& records, const std::map<Record, std::string>& groups, std::span<const std::string> left_out) {
    std::set<Record> kept;
    for (const Record& rec : records) {
        const auto g = groups.find(rec);
        if (g == groups.end() || std::find(left_out.begin(), left_out.end(), g->second) == left_out.end()) kept.insert(rec);
    }
    return write_list(kept);
}
}  // namespace

std::uint64_t describe_ahead(const GraphicsPipelineDesc& d) { return recordable(d) ? keep_described(graphics_record(d)) : 0; }
std::uint64_t describe_ahead(const ComputePipelineDesc& d) { return d.compute != nullptr && d.compute->code_hash() != 0 ? keep_described(compute_record(d)) : 0; }
void note_described_made(const Device& device, std::uint64_t record, bool made) {
    if (record == 0) return;
    Described& d = described();
    const std::lock_guard lock(d.mutex);
    const auto it = d.made.try_emplace({&device, record}, 0u).first;
    if (made) ++it->second;
    else if (it->second <= 1) d.made.erase(it);
    else --it->second;
}
std::vector<std::uint8_t> described_pipelines() {
    Described& d = described();
    const std::lock_guard lock(d.mutex);
    return write_list(d.records);
}
std::vector<std::uint8_t> described_pipelines_without(std::span<const std::string> groups, const Device* unmade_on) {
    Described& d = described();
    const std::lock_guard lock(d.mutex);
    if (unmade_on == nullptr) return write_without(d.records, d.groups, groups);
    std::set<Record> unmade;
    for (const Record& rec : d.records) if (!d.made.contains({unmade_on, record_hash(rec)})) unmade.insert(rec);
    return write_without(unmade, d.groups, groups);
}
std::vector<std::string> described_pipeline_groups() {
    Described& d = described();
    const std::lock_guard lock(d.mutex);
    std::set<std::string> out;
    for (const auto& [rec, group] : d.groups) out.insert(group);
    return {out.begin(), out.end()};
}
std::vector<std::uint8_t> pipeline_list_with_features(std::span<const std::uint8_t> list, std::span<const std::string> features) {
    std::set<Record> records;
    read_list(list, records);
    records.insert(feature_record({}));
    for (const std::string& f : features) records.insert(feature_record(f));
    return write_list(records);
}
bool pipeline_list_features(std::span<const std::uint8_t> list, std::vector<std::string>& features) {
    std::set<Record> records;
    read_list(list, records);
    features.clear();
    bool known = false;
    for (const Record& rec : records) {
        if (rec[0] != kFeature) continue;
        Reader r{rec, 1};
        std::string name = r.str();
        if (!r.ok) continue;
        if (name.empty()) known = true;
        else features.push_back(std::move(name));
    }
    return known;
}
std::vector<std::uint8_t> pipeline_list_with_tier(std::span<const std::uint8_t> list, std::string_view tier, std::span<const std::uint8_t> made) {
    std::set<Record> records, of_tier;
    read_list(list, records);
    read_list(made, of_tier);
    std::set<std::uint64_t> hashes;
    std::erase_if(records, [&](const Record& rec) {
        std::set<std::uint64_t> known;
        if (rec[0] != kTier || read_tier(rec, known) != tier) return false;
        hashes.merge(known);
        return true;
    });
    for (const Record& rec : of_tier)
        if (is_pipeline(rec)) hashes.insert(record_hash(rec));
    records.insert(tier_record(tier, hashes));
    return write_list(records);
}
std::vector<std::uint8_t> pipeline_list_beside(std::span<const std::uint8_t> own, std::span<const std::uint8_t> built) {
    std::set<Record> records, of_build, out;
    read_list(own, records);
    read_list(built, of_build);
    std::set<std::string, std::less<>> tiers;
    std::set<std::uint64_t> listed;
    for (const Record& rec : of_build) {
        std::set<std::uint64_t> known;
        if (rec[0] == kTier) tiers.emplace(read_tier(rec, known));
        else if (is_pipeline(rec)) listed.insert(record_hash(rec));
    }
    for (const Record& rec : records) {
        std::set<std::uint64_t> known;
        const std::string_view tier = rec[0] == kTier ? read_tier(rec, known) : std::string_view{};
        if (!tiers.contains(tier)) { out.insert(rec); continue; }
        std::erase_if(known, [&](std::uint64_t hash) { return listed.contains(hash); });
        out.insert(tier_record(tier, known));
    }
    return write_list(out);
}
std::vector<std::uint8_t> pipeline_list_of_tier(std::span<const std::uint8_t> list, std::string_view tier) {
    std::set<Record> records;
    read_list(list, records);
    std::set<std::uint64_t> own, others;
    bool named = false;
    for (const Record& rec : records) {
        std::set<std::uint64_t> known;
        if (rec[0] != kTier) continue;
        const bool is_own = read_tier(rec, known) == tier;
        named = named || is_own;
        (is_own ? own : others).merge(known);
    }
    if (!named) return write_list(records);
    std::set<Record> left_out;
    for (const Record& rec : records) {
        if (!is_pipeline(rec)) continue;
        if (const std::uint64_t hash = record_hash(rec); others.contains(hash) && !own.contains(hash)) left_out.insert(rec);
    }
    if (left_out.empty()) return write_list(records);
    std::set<std::uint64_t> asked, dropped;
    for (const Record& rec : records) {
        if (!is_pipeline(rec)) continue;
        std::set<std::uint64_t>& keys = left_out.contains(rec) ? dropped : asked;
        Reader r{rec, 1};
        keys.insert(r.u64());
        if (rec[0] == kGraphics) keys.insert(r.u64());
    }
    std::erase_if(records, [&](const Record& rec) {
        if (rec[0] != kShader) return left_out.contains(rec);
        const std::uint64_t key = Reader{rec, 1}.u64();
        return dropped.contains(key) && !asked.contains(key);
    });
    return write_list(records);
}

struct PipelineRecording::Data {
    std::set<Record> incoming, records;
    std::set<const CompiledObject*> pending;
};

PipelineRecording::PipelineRecording() : data_(std::make_unique<Data>()) {
    const std::lock_guard lock(g_view_mutex);
    g_view.store(this);
}
PipelineRecording::~PipelineRecording() { stop(); }
void PipelineRecording::stop() {
    const std::lock_guard lock(g_view_mutex);
    if (g_view.load() == this) g_view.store(nullptr);
}
bool PipelineRecording::begin(const CompiledObject* object) {
    if (!g_view.load(std::memory_order_relaxed)) return false;
    const std::lock_guard lock(g_view_mutex);
    auto* view = g_view.load();
    if (!view || !view->playing_.load(std::memory_order_relaxed)) return false;
    view->data_->pending.insert(object);
    view->asked_.fetch_add(1, std::memory_order_relaxed);
    return true;
}
std::vector<std::uint8_t> PipelineRecording::list() {
    std::set<Record> incoming;
    {
        const std::lock_guard lock(g_view_mutex);
        incoming.swap(data_->incoming);
    }
    auto& records = data_->records;
    records.merge(incoming);
    std::set<std::uint64_t> needed;
    for (const Record& rec : records) {
        if (rec[0] == kShader) continue;
        Reader r{rec, 1};
        needed.insert(r.u64());
        if (rec[0] == kGraphics) needed.insert(r.u64());
    }
    std::set<Record> selected;
    for (const Record& rec : records)
        if (rec[0] != kShader || needed.contains(Reader{rec, 1}.u64())) selected.insert(selected.end(), rec);
    return write_list(selected);
}

CompiledObject::CompiledObject(const ShaderDesc& d) {
    if (platform::progress_steps_on()) platform::progress_step("shader " + object_name(d.name, d.entry));
    start(true);
    shader_desc_ = &d;
    // a shader without its derivation key is not found again in a pack or a cache
    if (d.code_hash == 0 || (!g_recording.load(std::memory_order_relaxed) && !g_view.load(std::memory_order_relaxed))) return;
    Writer w;
    w.u8(kShader);
    w.u64(d.code_hash);
    w.u8(static_cast<std::uint64_t>(d.stage));
    for (const std::uint32_t t : d.threadgroup) w.u32(t);
    w.str(d.entry);
    w.u32(d.bindings.size());
    for (const ShaderBinding& b : d.bindings) {
        w.str(b.name);
        w.u8(static_cast<std::uint64_t>(b.kind));
        w.u32(b.set);
        w.u32(b.slot);
        w.u32(b.size);
        w.u8(b.writable ? 1 : 0);
    }
    if (g_view.load(std::memory_order_relaxed)) {
        const std::lock_guard lock(g_view_mutex);
        if (auto* view = g_view.load()) view->data_->incoming.insert(w.out);
    }
    if (g_recording.load(std::memory_order_relaxed)) keep(std::move(w.out));
}

CompiledObject::CompiledObject(const GraphicsPipelineDesc& d) {
    if (platform::progress_steps_on()) platform::progress_step((d.listed_only ? "list " : "pipeline ") + object_name(d.name, {}));
    start(false);
    graphics_ = &d;
    if ((d.listed_only || !PipelineRecording::begin(this)) && !g_recording.load(std::memory_order_relaxed)) return;
    if (!recordable(d)) return;
    record_ = graphics_record(d);
    (void)begin_pipeline(record_, this, false);
}

CompiledObject::CompiledObject(const ComputePipelineDesc& d) {
    if (platform::progress_steps_on()) platform::progress_step("compute " + object_name(d.name, {}));
    start(false);
    compute_ = &d;
    if (!PipelineRecording::begin(this) && !g_recording.load(std::memory_order_relaxed)) return;
    if (d.compute == nullptr || d.compute->code_hash() == 0) return;
    record_ = compute_record(d);
    (void)begin_pipeline(record_, this, false);
}

PipelineHandle CompiledObject::made(PipelineHandle pipeline) noexcept {
    made_ = pipeline.valid();
    return pipeline;
}

void CompiledObject::keep_record() noexcept {
    if (!shader_ && g_view.load(std::memory_order_relaxed)) {
        const std::lock_guard lock(g_view_mutex);
        if (auto* view = g_view.load(); view && view->data_->pending.erase(this)) {
            if (made_ && !listed_ && !record_.empty() && view->data_->incoming.insert(record_).second)
                view->revision_.fetch_add(1, std::memory_order_release);
            view->finished_.fetch_add(1, std::memory_order_release);
        }
    }
    if (record_.empty()) return;
    const bool made = made_ && g_recording.load(std::memory_order_relaxed);
    if (made && record_[0] == kGraphics && !listed_) {
        Recorder& r = recorder();
        const std::lock_guard lock(r.mutex);
        r.made.insert(record_hash(record_));
    }
    keep(std::move(record_), this, made);
}

void CompiledObject::note_made() noexcept {
    if (handed_ || !g_noting.load(std::memory_order_relaxed)) return;
    if (shader_desc_ != nullptr) note_shader(*shader_desc_);
    else if (graphics_ != nullptr) note_pipeline("pipeline", graphics_->name, graphics_->vertex, graphics_->fragment);
    else if (compute_ != nullptr) note_pipeline("compute pipeline", compute_->name, compute_->compute, nullptr);
}

void record_pipelines(bool on) noexcept {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    if (on && !g_recording.load(std::memory_order_relaxed)) {
        r.records.clear();
        r.made.clear();
        r.groups.clear();
        Described& d = described();
        const std::lock_guard described_lock(d.mutex);
        d.records.clear();
        d.groups.clear();
    }
    g_recording.store(on, std::memory_order_relaxed);
}

void record_described_pipelines() {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    if (!g_recording.load(std::memory_order_relaxed)) return;
    Described& d = described();
    const std::lock_guard described_lock(d.mutex);
    // a described pipeline carries the group it was described in, whatever group made it first; one a frame drew stays without
    for (const Record& rec : d.records) {
        const bool drawn = r.records.contains(rec) && !r.groups.contains(rec);
        r.records.insert(rec);
        if (drawn) continue;
        if (const auto g = d.groups.find(rec); g != d.groups.end()) r.groups.insert_or_assign(rec, g->second);
        else r.groups.erase(rec);
    }
}

std::vector<std::uint8_t> recorded_pipelines() {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    return write_list(r.records);
}

std::set<std::uint64_t> made_graphics_pipelines() {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    return r.made;
}
std::uint64_t graphics_record_hash(const GraphicsPipelineDesc& d) { return recordable(d) ? record_hash(graphics_record(d)) : 0; }

RecordGroup::RecordGroup(std::string_view group) noexcept : previous_(t_group) { t_group = group; }
RecordGroup::~RecordGroup() { t_group = previous_; }
std::string_view record_group() noexcept { return t_group; }

std::vector<std::string> recorded_pipeline_groups() {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    std::set<std::string> groups;
    for (const auto& [rec, group] : r.groups) groups.insert(group);
    return {groups.begin(), groups.end()};
}

std::vector<std::uint8_t> recorded_pipelines_without(std::span<const std::string> groups) {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    std::set<Record> kept;
    std::set<std::uint64_t> left_out_shaders, asked;
    for (const Record& rec : r.records) {
        const auto g = r.groups.find(rec);
        const bool leave = g != r.groups.end() && std::find(groups.begin(), groups.end(), g->second) != groups.end();
        if (rec[0] == kShader) { kept.insert(rec); continue; }
        Reader rd{rec, 1};
        const std::uint64_t first = rd.u64(), second = rec[0] == kGraphics ? rd.u64() : 0;
        if (leave) {
            left_out_shaders.insert(first);
            if (second != 0) left_out_shaders.insert(second);
            continue;
        }
        kept.insert(rec);
        asked.insert(first);
        if (second != 0) asked.insert(second);
    }
    // a shader only left-out pipelines asked for leaves with them
    std::erase_if(kept, [&](const Record& rec) {
        if (rec[0] != kShader) return false;
        Reader rd{rec, 1};
        const std::uint64_t key = rd.u64();
        return left_out_shaders.contains(key) && !asked.contains(key);
    });
    return write_list(kept);
}

std::vector<std::uint8_t> merge_pipeline_lists(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) {
    return merge_pipeline_lists_without(a, b, {}, {});
}

std::vector<std::uint8_t> merge_pipeline_lists_without(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b,
                                                       std::span<const std::string_view> entries, std::string_view binding) {
    std::set<Record> records;
    read_list(a, records);
    read_list(b, records);
    if (entries.empty()) return write_list(records);
    std::set<std::uint64_t> skip;
    for (const Record& rec : records) {
        if (rec[0] != kShader) continue;
        Reader r{rec, 1};
        const std::uint64_t key = r.u64();
        if (r.u8() != static_cast<std::uint8_t>(ShaderStage::Compute)) continue;
        r.skip(12);  // threadgroup
        if (std::ranges::find(entries, r.view()) == entries.end()) continue;
        for (std::uint32_t n = r.u32(); n && r.ok; --n) {
            const auto name = r.view();
            r.skip(1 + 4 + 4 + 4 + 1);  // kind, set, slot, size, writable
            if (r.ok && name == binding) { skip.insert(key); break; }
        }
    }
    if (!skip.empty()) std::erase_if(records, [&](const Record& rec) {
        return (rec[0] == kShader || rec[0] == kCompute) && skip.contains(Reader{rec, 1}.u64());
    });
    return write_list(records);
}

std::vector<std::uint8_t> subtract_pipeline_lists(std::span<const std::uint8_t> list, std::span<const std::uint8_t> made) {
    std::set<Record> records, done;
    read_list(list, records);
    read_list(made, done);
    for (const Record& r : done)
        if (r[0] != kShader && r[0] != kTier) records.erase(r);
    // a shader the start made stays only where a pipeline still to make asks for it
    std::set<std::uint64_t> asked;
    for (const Record& r : records) {
        if (r[0] != kGraphics && r[0] != kCompute) continue;
        Reader rd{r, 1};
        asked.insert(rd.u64());
        if (r[0] == kGraphics) asked.insert(rd.u64());
    }
    for (const Record& r : done) {
        Reader rd{r, 1};
        if (r[0] == kShader && !asked.contains(rd.u64())) records.erase(r);
    }
    return write_list(records);
}

std::size_t pipeline_list_size(std::span<const std::uint8_t> list) {
    std::set<Record> records;
    read_list(list, records);
    return static_cast<std::size_t>(std::count_if(records.begin(), records.end(), [](const Record& r) { return r[0] == kGraphics || r[0] == kCompute; }));
}

namespace {
// The offsets of a graphics record's colour target formats.
bool color_format_offsets(const Record& rec, std::vector<std::size_t>& out, std::size_t* end = nullptr) {
    Reader r{rec, 17};
    const std::uint32_t attributes = r.u32();
    for (std::uint32_t i = 0; i < attributes && r.ok; ++i) {
        (void)r.u32();
        (void)r.u8();
        (void)r.u32();
        (void)r.u32();
        (void)r.str();
        (void)r.u32();
    }
    const std::uint32_t buffers = r.u32();
    for (std::uint32_t i = 0; i < buffers && r.ok; ++i) r.skip(6);
    r.skip(4 + 4 + 4 + 3 + 7);
    const std::uint32_t colors = r.u32();
    if (!r.ok || colors > kMaxColorTargets) return false;
    for (std::uint32_t i = 0; i < colors && r.ok; ++i) {
        out.push_back(r.at);
        r.skip(9);
    }
    if (end != nullptr) *end = r.at;
    return r.ok;
}

struct DroppedUnsupported { std::size_t samples = 0, capture = 0; };

// Drops graphics records whose sample count or vertex capture the device lacks, and the shaders only they ask for.
DroppedUnsupported drop_unsupported(std::set<Record>& records, const Capabilities& caps) {
    std::set<std::uint64_t> dropped, asked;
    DroppedUnsupported out;
    for (auto it = records.begin(); it != records.end();) {
        const Record& rec = *it;
        if (rec[0] != kGraphics && rec[0] != kCompute) { ++it; continue; }
        Reader keys{rec, 1};
        const std::uint64_t first = keys.u64(), second = rec[0] == kGraphics ? keys.u64() : 0;
        std::vector<std::size_t> colors;
        std::size_t end = 0;
        bool lacks_samples = false, lacks_capture = false;
        if (rec[0] == kGraphics && color_format_offsets(rec, colors, &end)) {
            Reader r{rec, end};
            r.skip(1);
            const std::uint32_t samples = r.u32();
            r.skip(1);
            const std::uint32_t captures = r.u32();
            lacks_samples = r.ok && supported_samples(caps, samples) != std::max(samples, 1u);
            lacks_capture = r.ok && captures != 0 && !caps.vertex_capture;
        }
        const bool lacks = lacks_samples || lacks_capture;
        std::set<std::uint64_t>& keys_of = lacks ? dropped : asked;
        keys_of.insert(first);
        if (second != 0) keys_of.insert(second);
        if (!lacks) { ++it; continue; }
        it = records.erase(it);
        if (lacks_samples) ++out.samples;
        else ++out.capture;
    }
    if (out.samples == 0 && out.capture == 0) return out;
    std::erase_if(records, [&](const Record& rec) {
        Reader r{rec, 1};
        const std::uint64_t key = r.u64();
        return rec[0] == kShader && dropped.contains(key) && !asked.contains(key);
    });
    return out;
}
}  // namespace

std::vector<std::uint8_t> supported_pipeline_list(std::span<const std::uint8_t> list, const Capabilities& caps) {
    std::set<Record> records;
    read_list(list, records);
    (void)drop_unsupported(records, caps);
    return write_list(records);
}

std::vector<std::uint8_t> retarget_pipeline_list(std::span<const std::uint8_t> list, const std::function<const RetargetedShader*(std::uint64_t key)>& find,
                                                 std::span<const std::pair<Format, Format>> formats) {
    std::set<Record> in, out;
    read_list(list, in);
    std::map<std::uint64_t, std::uint64_t> renamed;  // a pipeline record's hash here and there
    const auto put_key = [](Record& rec, std::size_t at, std::uint64_t key) { for (int i = 0; i < 8; ++i) rec[at + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(key >> (8 * i)); };
    for (const Record& rec : in) {
        if (rec[0] == kFeature) { out.insert(rec); continue; }
        Reader r{rec, 1};
        const RetargetedShader* first = find(r.u64());
        if (rec[0] == kShader) {
            const std::uint64_t stage = r.u8();
            for (int i = 0; i < 3; ++i) (void)r.u32();
            const std::string entry = r.str();
            if (!r.ok || first == nullptr) continue;
            Writer w;
            w.u8(kShader);
            w.u64(first->key);
            w.u8(stage);
            for (const std::uint32_t t : first->threadgroup) w.u32(t);
            w.str(entry);
            w.u32(first->bindings.size());
            for (const RetargetedShader::Binding& b : first->bindings) {
                w.str(b.name);
                w.u8(static_cast<std::uint64_t>(b.kind));
                w.u32(b.set);
                w.u32(b.slot);
                w.u32(b.size);
                w.u8(b.writable ? 1 : 0);
            }
            out.insert(std::move(w.out));
            continue;
        }
        if (rec[0] != kGraphics && rec[0] != kCompute) continue;
        const std::uint64_t second_key = rec[0] == kGraphics ? r.u64() : 0;
        const RetargetedShader* second = second_key != 0 ? find(second_key) : nullptr;
        if (!r.ok || first == nullptr || (second_key != 0 && second == nullptr)) continue;
        Record copy = rec;
        put_key(copy, 1, first->key);
        if (second != nullptr) put_key(copy, 9, second->key);
        std::vector<std::size_t> colors;
        if (rec[0] == kGraphics && !formats.empty() && color_format_offsets(copy, colors))
            for (const std::size_t at : colors)
                for (const auto& [from, to] : formats)
                    if (copy[at] == static_cast<std::uint8_t>(from)) { copy[at] = static_cast<std::uint8_t>(to); break; }
        renamed.emplace(record_hash(rec), record_hash(copy));
        out.insert(std::move(copy));
    }
    for (const Record& rec : in) {
        if (rec[0] != kTier) continue;
        std::set<std::uint64_t> here, there;
        const std::string_view tier = read_tier(rec, here);
        for (const std::uint64_t hash : here)
            if (const auto it = renamed.find(hash); it != renamed.end()) there.insert(it->second);
        out.insert(tier_record(tier, there));
    }
    return write_list(out);
}

std::vector<ListedPipeline> describe_pipeline_list(std::span<const std::uint8_t> list) {
    std::set<Record> records;
    read_list(list, records);
    struct Named { std::string entry, binding; };
    std::map<std::uint64_t, Named> shaders;
    for (const Record& rec : records) {
        if (rec[0] != kShader) continue;
        Reader r{rec, 1};
        const std::uint64_t key = r.u64();
        r.skip(1 + 12);
        Named n;
        n.entry = r.str();
        if (r.u32() != 0) n.binding = r.str();
        if (r.ok) shaders.emplace(key, std::move(n));
    }
    std::vector<ListedPipeline> out;
    for (const Record& rec : records) {
        if (rec[0] != kGraphics && rec[0] != kCompute) continue;
        Reader r{rec, 1};
        ListedPipeline p;
        p.compute = rec[0] == kCompute;
        p.first_key = r.u64();
        if (!p.compute) {
            p.second_key = r.u64();
            p.attributes = r.u32();
            for (std::uint32_t i = 0; i < p.attributes && r.ok; ++i) {
                r.skip(4 + 1 + 4 + 4);
                (void)r.str();
                r.skip(4);
            }
            const std::uint32_t buffers = r.u32();
            for (std::uint32_t i = 0; i < buffers && r.ok; ++i) r.skip(6);
            r.skip(1);
            p.cull = static_cast<CullMode>(r.u8());
            r.skip(2 + 8);
            p.depth_test = r.u8() != 0;
            p.depth_write = r.u8() != 0;
            r.skip(1);
            p.stencil_enabled = r.u8() != 0;
            r.skip(6);
            const std::uint32_t colors = r.u32();
            if (!r.ok || colors > kMaxColorTargets) continue;
            for (std::uint32_t i = 0; i < colors; ++i) {
                p.color_formats.push_back(static_cast<Format>(r.u8()));
                r.skip(8);
            }
            p.depth_format = static_cast<Format>(r.u8());
            p.samples = r.u32();
            p.alpha_to_coverage = r.u8() != 0;
            const std::uint32_t captures = r.u32();
            if (!r.ok || captures > kMaxCaptureOutputs) continue;
            p.capture_outputs.reserve(captures);
            for (std::uint32_t i = 0; i < captures && r.ok; ++i) p.capture_outputs.push_back(r.str());
        }
        if (!r.ok || r.at != rec.size()) continue;
        if (const auto it = shaders.find(p.first_key); it != shaders.end()) { p.first_entry = it->second.entry; p.first_binding = it->second.binding; }
        if (const auto it = shaders.find(p.second_key); p.second_key != 0 && it != shaders.end()) p.second_entry = it->second.entry;
        out.push_back(std::move(p));
    }
    return out;
}

std::string listed_pipeline_line(const ListedPipeline& p) {
    const auto named = [](const std::string& entry, std::uint64_t key) {
        const std::string hex = pipeline_key_hex(key);
        return entry.empty() ? "unnamed " + hex : entry + " " + hex.substr(0, 8);
    };
    std::string s = p.compute ? "compute " : "graphics ";
    s += named(p.first_entry, p.first_key);
    if (p.compute) {
        if (!p.first_binding.empty()) s += " (" + p.first_binding + ")";
        return s;
    }
    if (p.second_key != 0) s += " + " + named(p.second_entry, p.second_key);
    s += ", " + std::to_string(p.attributes) + (p.attributes == 1 ? " attribute" : " attributes");
    for (const Format f : p.color_formats) s += ", " + std::string(format_name(f));
    if (p.depth_format != Format::Unknown) s += ", depth " + std::string(format_name(p.depth_format));
    s += ", " + std::to_string(p.samples) + (p.samples == 1 ? " sample" : " samples");
    s += p.cull == CullMode::Back ? ", cull back" : p.cull == CullMode::Front ? ", cull front" : ", cull none";
    if (p.depth_test || p.depth_write) s += std::string(", depth") + (p.depth_test ? " test" : "") + (p.depth_write ? " write" : "");
    if (p.stencil_enabled) s += ", stencil";
    if (p.alpha_to_coverage) s += ", alpha to coverage";
    if (!p.capture_outputs.empty()) {
        s += ", capture";
        for (const std::string& output : p.capture_outputs) s += " " + output;
    }
    return s;
}

namespace {
std::uint64_t by_key_of(const Record& rec) {
    Reader r{rec, 1};
    return r.u64();
}
}  // namespace

BootReplay::BootReplay() { g_boot.store(true); }
BootReplay::~BootReplay() {
    Recorder& r = recorder();
    const std::lock_guard lock(r.mutex);
    g_boot.store(false);
    r.making.clear();
    r.finished.notify_all();
}

namespace {
constexpr std::size_t kNamed = 8;
void note_remaining(std::size_t unmade) {
    if (unmade > kNamed) core::emit(core::Severity::Info, "rhi", "pipeline list: " + std::to_string(unmade - kNamed) + " more listed pipelines were not made ahead");
}
}  // namespace

std::size_t BootReplay::finish() {
    Recorder& r = recorder();
    {
        const std::lock_guard lock(r.mutex);
        skipped += std::erase_if(missed, [&](const auto& miss) { return r.records.contains(miss.first); });
    }
    for (std::size_t i = 0; i < std::min(kNamed, missed.size()); ++i) core::emit(core::Severity::Info, "rhi", missed[i].second);
    note_remaining(missed.size());
    return skipped;
}

namespace {
std::size_t replay_list(Device& device, std::span<const std::uint8_t> list, const std::atomic<bool>* cancel, const ParallelFor& parallel, ReplayPart part,
                        std::vector<std::uint8_t>* came_to, BootReplay* boot) {
    std::set<Record> records;
    read_list(list, records);
    const DroppedUnsupported lacking = drop_unsupported(records, device.capabilities());
    if (lacking.samples != 0 && part != ReplayPart::Shaders)
        core::emit(core::Severity::Info, "rhi", "pipeline list: " + std::to_string(lacking.samples) + (lacking.samples == 1 ? " listed pipeline asks" : " listed pipelines ask") +
                                                    " for a sample count the device lacks and " + (lacking.samples == 1 ? "was" : "were") + " left out");
    if (lacking.capture != 0 && part != ReplayPart::Shaders)
        core::emit(core::Severity::Info, "rhi", "pipeline list: " + std::to_string(lacking.capture) + (lacking.capture == 1 ? " listed pipeline asks" : " listed pipelines ask") +
                                                    " for vertex capture the device lacks and " + (lacking.capture == 1 ? "was" : "were") + " left out");
    auto cancelled = [&] { return cancel != nullptr && cancel->load(); };
    auto run = [&](std::size_t count, const std::function<void(std::size_t)>& body) {
        if (parallel) parallel(count, body);
        else for (std::size_t i = 0; i < count && !cancelled(); ++i) body(i);
    };
    // the shaders by key: made once each, out of the pack or the cache under the key the list names
    struct Shader {
        const Record* record = nullptr;
        std::unique_ptr<ShaderObject> object;
        std::string entry;
        std::vector<std::string> names;
        std::vector<ShaderBinding> bindings;
        ShaderDesc desc;
        bool unreadable = false;
    };
    std::map<std::uint64_t, std::size_t> by_key;
    std::vector<Shader> shaders;
    for (const Record& rec : records) {
        if (rec[0] != kShader) continue;
        Reader r{rec, 1};
        const std::uint64_t key = r.u64();
        if (r.ok && by_key.emplace(key, shaders.size()).second) shaders.emplace_back().record = &rec;
    }
    // the pipelines as descriptions, their shaders by index
    struct Pipeline {
        bool skipped = false;
        bool compute = false;
        std::uint64_t first_key = 0, second_key = 0;
        std::size_t first = SIZE_MAX, second = SIZE_MAX;
        std::vector<std::string> semantics;
        std::vector<VertexAttribute> attributes;
        std::vector<VertexBufferLayout> buffers;
        std::vector<std::string> capture_names;
        std::vector<std::string_view> capture_views;
        GraphicsPipelineDesc graphics;
        const Record* record = nullptr;
        bool ahead = false;  // made and kept ahead, or kept ahead already
        bool tried = false;
    };
    auto index_of = [&](std::uint64_t key) -> std::size_t {
        const auto it = by_key.find(key);
        if (it == by_key.end()) return SIZE_MAX;
        return it->second;
    };
    std::vector<Pipeline> pipelines, unlisted;
    for (const Record& rec : records) {
        Reader r{rec, 1};
        if (rec[0] == kCompute) {
            Pipeline p;
            p.record = &rec;
            p.compute = true;
            p.first_key = r.u64();
            p.first = index_of(p.first_key);
            if (r.ok && p.first != SIZE_MAX) pipelines.push_back(std::move(p));
            else if (r.ok) unlisted.push_back(std::move(p));
            continue;
        }
        if (rec[0] != kGraphics) continue;
        const std::uint64_t vertex = r.u64(), fragment = r.u64();
        Pipeline p;
        p.record = &rec;
        p.attributes.resize(std::min<std::uint32_t>(r.u32(), 64));
        for (VertexAttribute& a : p.attributes) {
            a.location = r.u32();
            a.format = static_cast<VertexFormat>(r.u8());
            a.offset = r.u32();
            a.buffer = r.u32();
            p.semantics.push_back(r.str());
            a.semantic_index = r.u32();
        }
        p.buffers.resize(std::min<std::uint32_t>(r.u32(), 64));
        for (VertexBufferLayout& l : p.buffers) {
            l.stride = r.u32();
            l.per_instance = r.u8() != 0;
            l.constant = r.u8() != 0;
        }
        GraphicsPipelineDesc& pd = p.graphics;
        pd.topology = static_cast<PrimitiveTopology>(r.u8());
        pd.raster.cull = static_cast<CullMode>(r.u8());
        pd.raster.front = static_cast<FrontFace>(r.u8());
        pd.raster.wireframe = r.u8() != 0;
        pd.raster.depth_bias = r.f32();
        pd.raster.slope_bias = r.f32();
        pd.depth.test = r.u8() != 0;
        pd.depth.write = r.u8() != 0;
        pd.depth.compare = static_cast<CompareOp>(r.u8());
        pd.depth.stencil.enabled = r.u8() != 0;
        pd.depth.stencil.compare = static_cast<CompareOp>(r.u8());
        pd.depth.stencil.fail = static_cast<StencilOp>(r.u8());
        pd.depth.stencil.depth_fail = static_cast<StencilOp>(r.u8());
        pd.depth.stencil.pass = static_cast<StencilOp>(r.u8());
        pd.depth.stencil.read_mask = r.u8();
        pd.depth.stencil.write_mask = r.u8();
        pd.color_count = r.u32();
        if (!r.ok || pd.color_count > kMaxColorTargets) continue;
        for (std::uint32_t i = 0; i < pd.color_count; ++i) {
            BlendState& b = pd.blend[i];
            pd.color_formats[i] = static_cast<Format>(r.u8());
            b.enabled = r.u8() != 0;
            b.src_color = static_cast<BlendFactor>(r.u8());
            b.dst_color = static_cast<BlendFactor>(r.u8());
            b.src_alpha = static_cast<BlendFactor>(r.u8());
            b.dst_alpha = static_cast<BlendFactor>(r.u8());
            b.color_op = static_cast<BlendOp>(r.u8());
            b.alpha_op = static_cast<BlendOp>(r.u8());
            b.write_mask = r.u8();
        }
        pd.depth_format = static_cast<Format>(r.u8());
        pd.samples = r.u32();
        pd.alpha_to_coverage = r.u8() != 0;
        const std::uint32_t captures = r.u32();
        if (!r.ok || captures > kMaxCaptureOutputs) continue;
        p.capture_names.reserve(captures);
        for (std::uint32_t i = 0; i < captures && r.ok; ++i) p.capture_names.push_back(r.str());
        if (!r.ok || r.at != rec.size()) continue;
        p.first_key = vertex;
        p.second_key = fragment;
        p.first = index_of(vertex);
        p.second = fragment != 0 ? index_of(fragment) : SIZE_MAX;
        if (p.first == SIZE_MAX || (fragment != 0 && p.second == SIZE_MAX)) { unlisted.push_back(std::move(p)); continue; }
        pipelines.push_back(std::move(p));
    }
    const auto make_shader = [&](std::size_t i) {
        Shader& s = shaders[i];
        if (cancelled()) return;
        Reader r{*s.record, 9};
        ShaderDesc& sd = s.desc;
        sd.stage = static_cast<ShaderStage>(r.u8());
        for (std::uint32_t& t : sd.threadgroup) t = r.u32();
        s.entry = r.str();
        const std::uint32_t count = r.u32();
        if (!r.ok || count > 256) return;
        s.names.resize(count);
        s.bindings.resize(count);
        for (std::uint32_t b = 0; b < count; ++b) {
            s.names[b] = r.str();
            s.bindings[b].kind = static_cast<BindingKind>(r.u8());
            s.bindings[b].set = r.u32();
            s.bindings[b].slot = r.u32();
            s.bindings[b].size = r.u32();
            s.bindings[b].writable = r.u8() != 0;
        }
        if (!r.ok || r.at != s.record->size()) return;
        jage::shaders::CompileResult compiled;
        if (!jage::shaders::read_entry(by_key_of(*s.record), compiled)) { s.unreadable = true; return; }
        for (std::uint32_t b = 0; b < count; ++b) s.bindings[b].name = s.names[b];
        sd.code = compiled.code;
        sd.entry = s.entry;
        sd.bindings = s.bindings;
        sd.code_hash = compiled.key;
        sd.name = "listed";
        const NoShaderTakenAhead own(part == ReplayPart::Pipelines);
        s.object = device.create_shader(sd);
        sd.code = {};
    };
    const auto make_pipeline = [&](Pipeline& p) {
        p.tried = true;
        const ShaderObject* first = shaders[p.first].object.get();
        const ShaderObject* second = p.second != SIZE_MAX ? shaders[p.second].object.get() : nullptr;
        if (p.compute) {
            if (first == nullptr || first->stage() != ShaderStage::Compute) return;
            ComputePipelineDesc cd;
            cd.compute = first;
            cd.name = "listed";
            if (device.holds_ahead(cd)) { p.ahead = true; return; }
            const PipelineHandle h = device.create_compute_pipeline(cd);
            if (h.valid()) device.keep_ahead(h);
            p.ahead = h.valid();
            return;
        }
        if (first == nullptr || first->stage() != ShaderStage::Vertex || (p.second != SIZE_MAX && (second == nullptr || second->stage() != ShaderStage::Fragment))) return;
        for (std::size_t a = 0; a < p.attributes.size(); ++a) p.attributes[a].semantic = p.semantics[a];
        GraphicsPipelineDesc pd = p.graphics;
        p.capture_views.assign(p.capture_names.begin(), p.capture_names.end());
        pd.attributes = p.attributes;
        pd.vertex_buffers = p.buffers;
        pd.capture_outputs = p.capture_views;
        pd.vertex = first;
        pd.fragment = second;
        pd.name = "listed";
        // one the device keeps ahead stays there, and one made here is kept at once: a create beside the replay takes either
        if (device.holds_ahead(pd)) { p.ahead = true; return; }
        const PipelineHandle h = device.create_graphics_pipeline(pd);
        if (h.valid()) device.keep_ahead(h);
        p.ahead = h.valid();
    };
    if (boot) {
        // A pipeline can start once its own stages are there. A stage shared by several is made once.
        std::vector<std::once_flag> stages(shaders.size());
        std::atomic_flag first_made{};
        run(pipelines.size(), [&](std::size_t i) {
            if (cancelled()) return;
            Pipeline& p = pipelines[i];
            const core::LoadWait wait("a listed pipeline and its stages");
            std::call_once(stages[p.first], make_shader, p.first);
            if (p.second != SIZE_MAX) std::call_once(stages[p.second], make_shader, p.second);
            if (cancelled()) return;
            if (!begin_pipeline(*p.record, &p, true)) { p.skipped = true; return; }
            make_pipeline(p);
            {
                Recorder& r = recorder();
                const std::lock_guard lock(r.mutex);
                finish_pipeline(r, *p.record, &p);
            }
            if (p.ahead && boot->first_made && !first_made.test_and_set()) boot->first_made();
        });
        // The list can also hold shaders no listed pipeline took.
        run(shaders.size(), [&](std::size_t i) { std::call_once(stages[i], make_shader, i); });
    } else {
        run(shaders.size(), make_shader);
        if (part == ReplayPart::Shaders) pipelines.clear();
        run(pipelines.size(), [&](std::size_t i) { if (!cancelled()) make_pipeline(pipelines[i]); });
    }
    std::size_t made = 0;
    for (const Pipeline& p : pipelines) {
        if (p.ahead) ++made;
        if (boot && p.skipped) ++boot->skipped;
    }
    if (came_to != nullptr) {
        std::set<Record> tried;
        for (const Pipeline& p : pipelines) {
            if (!p.tried) continue;
            tried.insert(*p.record);
            tried.insert(*shaders[p.first].record);
            if (p.second != SIZE_MAX) tried.insert(*shaders[p.second].record);
        }
        *came_to = write_list(tried);
    }
    if (part != ReplayPart::Shaders && !cancelled()) {
        // each listed pipeline left unmade, by its stages' entries and why
        const auto stage = [&](std::uint64_t key) {
            char hex[9];
            (void)std::snprintf(hex, sizeof hex, "%08llx", static_cast<unsigned long long>(key >> 32));
            const auto it = by_key.find(key);
            const std::string entry = it != by_key.end() && !shaders[it->second].entry.empty() ? shaders[it->second].entry : std::string("stage");
            return entry + " " + hex;
        };
        std::size_t unmade = 0;
        const auto note = [&](const Pipeline& p, const std::string& why) {
            if (!boot && ++unmade > kNamed) return;
            const std::string name = p.compute ? "compute " + stage(p.first_key) : "graphics " + stage(p.first_key) + (p.second_key != 0 ? " + " + stage(p.second_key) : std::string());
            const std::string message = "pipeline list: " + name + " was not made ahead: " + why;
            if (boot) boot->missed.emplace_back(*p.record, message);
            else core::emit(core::Severity::Info, "rhi", message);
        };
        const auto unreadable = [&](std::size_t index) { return index != SIZE_MAX && shaders[index].unreadable; };
        for (const Pipeline& p : unlisted) note(p, "a stage of it is not in the list");
        for (const Pipeline& p : pipelines) {
            if (p.ahead || p.skipped) continue;
            if (unreadable(p.first) || unreadable(p.second)) note(p, "its stage " + stage(unreadable(p.first) ? p.first_key : p.second_key) + " is in neither the shader pack nor the cache");
            else note(p, "the device refused it or a stage of it");
        }
        note_remaining(unmade);
    }
    if (part == ReplayPart::Pipelines) return made;
    for (Shader& s : shaders)
        if (s.object != nullptr) device.keep_ahead(s.desc, std::move(s.object));
    return made;
}

}  // namespace

std::size_t replay_pipelines(Device& device, std::span<const std::uint8_t> list, const std::atomic<bool>* cancel, const ParallelFor& parallel, ReplayPart part,
                             std::vector<std::uint8_t>* came_to) {
    return replay_list(device, list, cancel, parallel, part, came_to, nullptr);
}

std::size_t BootReplay::replay(Device& device, std::span<const std::uint8_t> list, const std::atomic<bool>* cancel, const ParallelFor& parallel) {
    return replay_list(device, list, cancel, parallel, ReplayPart::Everything, nullptr, this);
}

}  // namespace jage::rhi
