// Calls into Java over the backend seam: handles, classes, members, resolution, strings and results (manual 04, "Java calls").
#include <algorithm>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "java_backend.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/java.hpp"

namespace jage::platform::java {

Value Value::float_(float v) noexcept { return scalar(Type::Float, std::bit_cast<std::uint32_t>(v)); }
Value Value::double_(double v) noexcept { return scalar(Type::Double, std::bit_cast<std::uint64_t>(v)); }

double Result::as_real() const noexcept {
    if (value.element() == Type::Float) return static_cast<double>(std::bit_cast<float>(static_cast<std::uint32_t>(value.bits)));
    return std::bit_cast<double>(value.bits);
}

std::u16string_view Result::as_utf16() const noexcept {
    if (value.element() != Type::String || value.is_array() || value.is_null() || value.data == nullptr) return {};
    return {static_cast<const char16_t*>(value.data), value.count};
}

std::u16string_view Result::string_at(std::uint32_t index) const noexcept {
    if (value.element() != Type::String || !value.is_array() || value.data == nullptr || index >= value.count) return {};
    const Value& v = static_cast<const Value*>(value.data)[index];
    if (v.is_null() || v.data == nullptr) return {};
    return {static_cast<const char16_t*>(v.data), v.count};
}

namespace {

void append_utf8(std::string& out, char32_t c) {
    if (c < 0x80) out += static_cast<char>(c);
    else if (c < 0x800) {
        out += static_cast<char>(0xC0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xE0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
        out += static_cast<char>(0xF0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (c & 0x3F));
    }
}

}  // namespace

std::string Result::as_utf8() const {
    std::string out;
    const std::u16string_view s = as_utf16();
    for (std::size_t i = 0; i < s.size(); ++i) {
        char32_t c = s[i];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (s[++i] - 0xDC00);
        else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
        append_utf8(out, c);
    }
    return out;
}

std::string_view status_name(Status s) noexcept {
    switch (s) {
        case Status::Ok: return "Ok";
        case Status::NotAvailable: return "NotAvailable";
        case Status::NoClass: return "NoClass";
        case Status::NoMember: return "NoMember";
        case Status::Ambiguous: return "Ambiguous";
        case Status::Exception: return "Exception";
        case Status::BadArgument: return "BadArgument";
        case Status::Released: return "Released";
        case Status::Full: return "Full";
    }
    return "Unknown";
}

namespace {

using detail::Backend;
using detail::Id;
using detail::Listed;
using detail::Ref;
using detail::Slot;

constexpr std::uint32_t kBlockSlots = 1024;
constexpr std::uint32_t kBlocks = kMaxHandles / kBlockSlots;
constexpr std::uint32_t kFree = 0, kLive = 1, kDead = 2, kFinalizing = 3, kStateMask = 0xFF, kClassBit = 0x100;

std::atomic<Backend*> g_backend{nullptr};
std::atomic<std::uint32_t> g_epoch{1};

std::atomic<std::uint32_t> g_live{0}, g_peak{0};
std::atomic<std::uint64_t> g_calls{0}, g_exceptions{0}, g_resolutions{0}, g_scratch{0};
std::atomic<std::int64_t> g_java_ns{0};

// Per thread: whether it attached under the current backend, its last failure and its scratch.
struct ThreadState {
    std::uint32_t epoch = 0;
    bool attached = false;
    Error error;
    std::vector<char16_t> text;            // argument strings converted from UTF-8
    std::vector<unsigned char> result;     // result text, elements and string views
    std::uint64_t counted = 0;
    std::uint64_t last_frame = ~0ull;

    ~ThreadState() { g_scratch.fetch_sub(counted, std::memory_order_relaxed); }
    void account() noexcept {
        const std::uint64_t now = text.capacity() * sizeof(char16_t) + result.capacity();
        if (now != counted) {
            g_scratch.fetch_add(now - counted, std::memory_order_relaxed);
            counted = now;
        }
    }
};
constinit thread_local std::optional<ThreadState> t_state_slot;
ThreadState& thread_state() noexcept { return t_state_slot ? *t_state_slot : t_state_slot.emplace(); }

Status fail(Status s, std::string_view message, std::string_view exception_class = {}) {
    Error& e = thread_state().error;
    e.status = s;
    e.message.assign(message);
    e.exception_class.assign(exception_class);
    return s;
}

// The backend of this call with the calling thread attached; null answers NotAvailable (set by the caller).
Backend* ready() noexcept {
    Backend* b = g_backend.load(std::memory_order_acquire);
    if (b == nullptr) return nullptr;
    const std::uint32_t epoch = g_epoch.load(std::memory_order_acquire);
    ThreadState& state = thread_state();
    if (state.epoch != epoch) {
        state.epoch = epoch;
        state.attached = b->attach();
        if (!state.attached) core::emit(core::Severity::Warning, "platform", "java: the Java VM refused to attach a thread; its calls answer NotAvailable");
    }
    if (!state.attached || !b->available()) return nullptr;
    return b;
}

Status not_available() {
    if (g_backend.load(std::memory_order_acquire) == nullptr) return fail(Status::NotAvailable, "no Java VM on this platform");
    return fail(Status::NotAvailable, "no activity, or this thread does not attach to the Java VM");
}

// ---- handles ----

struct HandleSlot {
    std::atomic<Ref> ref{nullptr};
    std::atomic<std::uint32_t> generation{1};
    std::atomic<std::uint32_t> class_index{0};
    std::atomic<std::uint32_t> users{0};
    std::atomic<std::uint32_t> state{kFree};
};

std::atomic<HandleSlot*> g_blocks[kBlocks];
std::mutex g_handle_mutex;
std::vector<std::uint32_t> g_free_slots;
std::uint32_t g_next_slot = 0;

HandleSlot* slot_at(std::uint32_t index) noexcept {
    if (index >= kMaxHandles) return nullptr;
    HandleSlot* block = g_blocks[index / kBlockSlots].load(std::memory_order_acquire);
    return block == nullptr ? nullptr : block + index % kBlockSlots;
}

Status allocate(Backend* b, Ref global, std::uint32_t class_index, bool is_class, Handle& out) {
    std::uint32_t index = 0;
    {
        std::lock_guard lock(g_handle_mutex);
        if (!g_free_slots.empty()) {
            index = g_free_slots.back();
            g_free_slots.pop_back();
        } else if (g_next_slot < kMaxHandles) {
            index = g_next_slot++;
            if (g_blocks[index / kBlockSlots].load(std::memory_order_relaxed) == nullptr)
                g_blocks[index / kBlockSlots].store(new HandleSlot[kBlockSlots], std::memory_order_release);
        } else {
            b->delete_global(global);
            core::emit(core::Severity::Error, "platform", "java: " + std::to_string(kMaxHandles) + " handles are alive; a handle is not released somewhere");
            return fail(Status::Full, std::to_string(kMaxHandles) + " Java handles are alive");
        }
    }
    HandleSlot& s = *slot_at(index);
    s.ref.store(global, std::memory_order_relaxed);
    s.class_index.store(class_index, std::memory_order_relaxed);
    s.state.store(kLive | (is_class ? kClassBit : 0u), std::memory_order_seq_cst);
    const std::uint32_t live = g_live.fetch_add(1, std::memory_order_relaxed) + 1;
    std::uint32_t peak = g_peak.load(std::memory_order_relaxed);
    while (live > peak && !g_peak.compare_exchange_weak(peak, live, std::memory_order_relaxed)) {}
    out = (static_cast<std::uint64_t>(s.generation.load(std::memory_order_relaxed)) << 32) | (index + 1);
    return Status::Ok;
}

void finalize(HandleSlot& s, std::uint32_t index) noexcept {
    std::uint32_t dead = s.state.load(std::memory_order_seq_cst);
    if ((dead & kStateMask) != kDead || !s.state.compare_exchange_strong(dead, kFinalizing, std::memory_order_seq_cst)) return;
    Ref r = s.ref.exchange(nullptr, std::memory_order_acq_rel);
    Backend* b = g_backend.load(std::memory_order_acquire);
    if (r != nullptr && b != nullptr && ready() != nullptr) b->delete_global(r);
    std::uint32_t g = s.generation.load(std::memory_order_relaxed) + 1;
    if (g == 0) g = 1;
    s.generation.store(g, std::memory_order_seq_cst);
    s.class_index.store(0, std::memory_order_relaxed);
    s.state.store(kFree, std::memory_order_seq_cst);
    g_live.fetch_sub(1, std::memory_order_relaxed);
    std::lock_guard lock(g_handle_mutex);
    g_free_slots.push_back(index);
}

// A handle held for the length of one call: a release meanwhile waits for it to end.
class Pin {
public:
    Pin() = default;
    Pin(const Pin&) = delete;
    Pin& operator=(const Pin&) = delete;
    ~Pin() { drop(); }
    bool take(Handle h) noexcept {
        drop();
        const auto index = static_cast<std::uint32_t>(h & 0xFFFFFFFFu);
        const auto generation = static_cast<std::uint32_t>(h >> 32);
        if (index == 0) return false;
        HandleSlot* s = slot_at(index - 1);
        if (s == nullptr) return false;
        s->users.fetch_add(1, std::memory_order_seq_cst);
        slot_ = s;
        index_ = index - 1;
        if (s->generation.load(std::memory_order_seq_cst) != generation || (s->state.load(std::memory_order_seq_cst) & kStateMask) != kLive) {
            drop();
            return false;
        }
        ref_ = s->ref.load(std::memory_order_acquire);
        return true;
    }
    void drop() noexcept {
        if (slot_ == nullptr) return;
        HandleSlot* s = slot_;
        slot_ = nullptr;
        ref_ = nullptr;
        if (s->users.fetch_sub(1, std::memory_order_seq_cst) == 1 && (s->state.load(std::memory_order_seq_cst) & kStateMask) == kDead) finalize(*s, index_);
    }
    [[nodiscard]] Ref ref() const noexcept { return ref_; }
    [[nodiscard]] bool is_class() const noexcept { return slot_ != nullptr && (slot_->state.load(std::memory_order_relaxed) & kClassBit) != 0; }
    [[nodiscard]] HandleSlot* slot() const noexcept { return slot_; }

private:
    HandleSlot* slot_ = nullptr;
    std::uint32_t index_ = 0;
    Ref ref_ = nullptr;
};

void reset_handles(Backend* old) noexcept {
    std::lock_guard lock(g_handle_mutex);
    for (std::uint32_t i = 0; i < g_next_slot; ++i) {
        HandleSlot& s = *slot_at(i);
        Ref r = s.ref.exchange(nullptr);
        if (r != nullptr && old != nullptr) old->delete_global(r);
        std::uint32_t g = s.generation.load() + 1;
        s.generation.store(g == 0 ? 1 : g);
        s.class_index.store(0);
        s.state.store(kFree);
    }
    g_free_slots.clear();
    for (std::uint32_t i = g_next_slot; i-- > 0;) g_free_slots.push_back(i);
    g_live.store(0);
    g_peak.store(0);
}

// ---- classes ----

struct ClassEntry {
    Ref global = nullptr;
    std::string name;
    std::unordered_map<std::string, std::vector<Listed>> listings;  // "<kind>name"; under g_class_mutex
};
constexpr std::uint32_t kClassBlock = 256, kClassBlocks = 64;
std::atomic<ClassEntry*> g_class_blocks[kClassBlocks];
std::atomic<std::uint32_t> g_class_count{0};
std::mutex g_class_mutex;
struct NameHash {
    using is_transparent = void;
    std::size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};
std::unordered_map<std::string, std::uint32_t, NameHash, std::equal_to<>> g_class_names;

ClassEntry* class_at(std::uint32_t index) noexcept {  // index 1-based
    if (index == 0 || index > g_class_count.load(std::memory_order_acquire)) return nullptr;
    return g_class_blocks[(index - 1) / kClassBlock].load(std::memory_order_acquire) + (index - 1) % kClassBlock;
}

// Adds a class under g_class_mutex; takes ownership of `global`.
// by_name: the class the app's loader gave for this name, so find_class answers it; a class reached from an object is not.
std::uint32_t add_class_locked(Ref global, std::string name, bool by_name) {
    const std::uint32_t index = g_class_count.load(std::memory_order_relaxed);
    if (index >= kClassBlock * kClassBlocks) return 0;
    if (g_class_blocks[index / kClassBlock].load(std::memory_order_relaxed) == nullptr)
        g_class_blocks[index / kClassBlock].store(new ClassEntry[kClassBlock], std::memory_order_release);
    ClassEntry& e = g_class_blocks[index / kClassBlock].load(std::memory_order_relaxed)[index % kClassBlock];
    e.global = global;
    e.name = std::move(name);
    if (by_name) g_class_names.emplace(e.name, index + 1);
    g_class_count.store(index + 1, std::memory_order_release);
    return index + 1;
}

// Class names are printable ASCII (an array's ends with ;), so no unchecked byte reaches the JNI lookup.
bool valid_class_name(std::string_view n) {
    if (n.empty() || n.size() > 1024) return false;
    for (std::size_t i = 0; i < n.size(); ++i) {
        const auto c = static_cast<unsigned char>(n[i]);
        if (c < 0x21 || c > 0x7E || c == '(' || c == ')') return false;
        if (c == ';' && !(n.front() == '[' && i + 1 == n.size())) return false;
    }
    return true;
}

template <class C> bool member_name(std::basic_string_view<C> n) {
    if (n.empty() || n.size() > 1024) return false;
    for (C ch : n) {
        const auto c = static_cast<std::uint32_t>(ch);
        if (c < 0x21 || c > 0x7E || c == ';' || c == '(' || c == ')' || c == '[' || c == '/' || c == '.') return false;
    }
    return true;
}

// The class of a binary name (a.b.C, [I, [La.b.C;), loaded once; 0 with the thread's error set.
std::uint32_t class_named(Backend* b, std::string_view binary, Status& status) {
    {
        std::lock_guard lock(g_class_mutex);
        if (auto it = g_class_names.find(binary); it != g_class_names.end()) return it->second;
    }
    Ref local = b->load_class(binary);
    std::string cls, msg;
    if (local == nullptr) {
        (void)b->take_exception(cls, msg);
        status = fail(Status::NoClass, "the app's class loader does not find " + std::string(binary) + (cls.empty() ? "" : " (" + cls + ")"));
        return 0;
    }
    // a class first reached from an object keeps its entry, which the name now names
    const std::uint32_t n = g_class_count.load(std::memory_order_acquire);
    std::uint32_t known = 0;
    for (std::uint32_t i = 1; i <= n && known == 0; ++i)
        if (b->same(class_at(i)->global, local)) known = i;
    if (known != 0) {
        b->delete_local(local);
        std::lock_guard lock(g_class_mutex);
        return g_class_names.emplace(std::string(binary), known).first->second;
    }
    Ref global = b->new_global(local);
    b->delete_local(local);
    std::lock_guard lock(g_class_mutex);
    if (auto it = g_class_names.find(binary); it != g_class_names.end()) {
        b->delete_global(global);
        return it->second;
    }
    const std::uint32_t index = add_class_locked(global, std::string(binary), true);
    if (index == 0) {
        b->delete_global(global);
        status = fail(Status::Full, "the class table is full");
    }
    return index;
}

// The entry of a class reference not known by name (an object's runtime class); the local stays the caller's.
std::uint32_t class_of_ref(Backend* b, Ref cls) {
    const std::uint32_t n = g_class_count.load(std::memory_order_acquire);
    for (std::uint32_t i = 1; i <= n; ++i)
        if (b->same(class_at(i)->global, cls)) return i;
    std::string name;
    if (!b->class_name(cls, name)) {
        std::string c, m;
        (void)b->take_exception(c, m);
        return 0;
    }
    // no known class is this one: a class of the same name from another loader is another class, with an entry of its own
    Ref global = b->new_global(cls);
    std::lock_guard lock(g_class_mutex);
    const std::uint32_t index = add_class_locked(global, std::move(name), false);
    if (index == 0) b->delete_global(global);
    return index;
}

// An object handle's class index, 0 when unknown or while the handle turns into a class handle (as_class).
std::uint32_t object_class_index(const Pin& pin) {
    const HandleSlot* slot = pin.slot();
    if ((slot->state.load(std::memory_order_seq_cst) & kClassBit) != 0) return 0;
    const std::uint32_t index = slot->class_index.load(std::memory_order_seq_cst);
    return (slot->state.load(std::memory_order_seq_cst) & kClassBit) != 0 ? 0 : index;
}

void store_object_class(const Pin& pin, std::uint32_t index) {
    HandleSlot* slot = pin.slot();
    std::uint32_t expected = 0;
    if ((slot->state.load(std::memory_order_seq_cst) & kClassBit) == 0) (void)slot->class_index.compare_exchange_strong(expected, index, std::memory_order_seq_cst);
}

std::uint32_t runtime_class(Backend* b, const Pin& pin) {
    if (!pin.is_class())
        if (const std::uint32_t known = object_class_index(pin); known != 0) return known;
    Ref local = b->object_class(pin.ref());
    if (local == nullptr) return 0;
    const std::uint32_t index = class_of_ref(b, local);
    b->delete_local(local);
    if (index != 0 && !pin.is_class()) store_object_class(pin, index);
    return index;
}

std::atomic<std::uint32_t> g_string_class{0}, g_object_class{0}, g_class_class{0}, g_activity_class{0};

std::uint32_t well_known(Backend* b, std::atomic<std::uint32_t>& cache, std::string_view name) {
    const std::uint32_t known = cache.load(std::memory_order_acquire);
    if (known != 0) return known;
    Status s = Status::Ok;
    const std::uint32_t found = class_named(b, name, s);
    cache.store(found, std::memory_order_release);
    return found;
}

// A handle of a java.lang.Class object (a result) becomes a class handle on its first use as one.
bool as_class(Backend* b, const Pin& pin) {
    if (pin.is_class()) return true;
    const std::uint32_t cc = well_known(b, g_class_class, "java.lang.Class");
    if (cc == 0 || !b->instance_of(pin.ref(), class_at(cc)->global)) return false;
    const std::uint32_t index = class_of_ref(b, pin.ref());
    if (index == 0) return false;
    // the bit first, then the index it names: an object reader that sees the new index sees the bit (object_class_index)
    HandleSlot* slot = pin.slot();
    std::uint32_t st = slot->state.load(std::memory_order_seq_cst);
    while ((st & kStateMask) == kLive && (st & kClassBit) == 0 && !slot->state.compare_exchange_weak(st, st | kClassBit, std::memory_order_seq_cst)) {}
    if ((slot->state.load(std::memory_order_seq_cst) & kClassBit) == 0) return false;
    slot->class_index.store(index, std::memory_order_seq_cst);
    return true;
}

// A class handle's class index; a handle that as_class turns on another thread may still hold its object index for a moment.
std::uint32_t class_handle_index(Backend* b, const Pin& pin) {
    const std::uint32_t index = pin.slot()->class_index.load(std::memory_order_seq_cst);
    const std::uint32_t cc = g_class_class.load(std::memory_order_acquire);
    return index != 0 && (cc == 0 || index != cc) ? index : class_of_ref(b, pin.ref());
}

void reset_classes(Backend* old) noexcept {
    std::lock_guard lock(g_class_mutex);
    const std::uint32_t n = g_class_count.load();
    for (std::uint32_t i = 1; i <= n; ++i) {
        ClassEntry& e = *(g_class_blocks[(i - 1) / kClassBlock].load() + (i - 1) % kClassBlock);
        if (old != nullptr && e.global != nullptr) old->delete_global(e.global);
        e = ClassEntry{};
    }
    g_class_names.clear();
    g_class_count.store(0);
    g_string_class.store(0);
    g_object_class.store(0);
    g_class_class.store(0);
    g_activity_class.store(0);
}

// ---- members ----

struct Param {
    Type type = Type::Void;
    bool array = false;
    std::uint32_t cls = 0;        // a reference type, or an array of references: its class
    std::uint32_t component = 0;  // an array of references: the element class
    bool takes_string = false;    // String assignable to it
    bool any_object = false;      // java.lang.Object: every object fits
};

// The last receiver class an instance member accepted, a subclass of its own: the next receiver of that class needs no Java check.
struct AcceptedClass {
    mutable std::atomic<std::uint32_t> index{0};
    AcceptedClass() = default;
    AcceptedClass(const AcceptedClass& o) noexcept : index(o.index.load(std::memory_order_relaxed)) {}
    AcceptedClass& operator=(const AcceptedClass& o) noexcept {
        index.store(o.index.load(std::memory_order_relaxed), std::memory_order_relaxed);
        return *this;
    }
};

struct MemberRecord {
    std::uint32_t cls = 0;
    MemberKind kind = MemberKind::Method;
    Id id = nullptr;
    std::uint32_t count = 0;
    Param params[kMaxArguments];
    Param ret;  // a field's type for fields
    std::string descriptor;
    AcceptedClass receiver;
};
constexpr std::uint32_t kMemberBlock = 256, kMemberBlocks = 256;
std::atomic<MemberRecord*> g_member_blocks[kMemberBlocks];
std::atomic<std::uint32_t> g_member_count{0};
std::mutex g_member_mutex;  // adding members, the descriptor map, the named table's writers
std::unordered_map<std::string, Member, NameHash, std::equal_to<>> g_by_descriptor;  // "<class> <kind> <name> <descriptor>"

const MemberRecord* member_at(Member m) noexcept {
    if (m == 0 || m > g_member_count.load(std::memory_order_acquire)) return nullptr;
    const auto index = static_cast<std::uint32_t>(m - 1);
    return g_member_blocks[index / kMemberBlock].load(std::memory_order_acquire) + index % kMemberBlock;
}

bool is_static(MemberKind k) { return k == MemberKind::StaticMethod || k == MemberKind::StaticField; }
bool is_field(MemberKind k) { return k == MemberKind::Field || k == MemberKind::StaticField; }

// One type of a descriptor at `at`; advances past it.
bool parse_type(std::string_view d, std::size_t& at, Type& type, bool& array, std::string& binary, bool allow_void) {
    array = false;
    binary.clear();
    if (at >= d.size()) return false;
    std::size_t start = at;
    if (d[at] == '[') {
        array = true;
        ++at;
        if (at < d.size() && d[at] == '[') {
            std::size_t inner = at;
            Type t;
            bool a;
            std::string unused;
            if (!parse_type(d, inner, t, a, unused, false)) return false;
            type = Type::Object;
            binary.assign(d.substr(start, inner - start));
            std::replace(binary.begin(), binary.end(), '/', '.');
            at = inner;
            return true;
        }
    }
    if (at >= d.size()) return false;
    const char c = d[at++];
    switch (c) {
        case 'Z': type = Type::Boolean; break;
        case 'B': type = Type::Byte; break;
        case 'C': type = Type::Char; break;
        case 'S': type = Type::Short; break;
        case 'I': type = Type::Int; break;
        case 'J': type = Type::Long; break;
        case 'F': type = Type::Float; break;
        case 'D': type = Type::Double; break;
        case 'V':
            if (!allow_void || array) return false;
            type = Type::Void;
            break;
        case 'L': {
            const std::size_t end = d.find(';', at);
            if (end == std::string_view::npos || end == at) return false;
            std::string name(d.substr(at, end - at));
            for (char ch : name)
                if (ch == '.' || ch == '[' || ch == '(' || ch == ')' || static_cast<unsigned char>(ch) < 0x21 || static_cast<unsigned char>(ch) > 0x7E) return false;
            std::replace(name.begin(), name.end(), '/', '.');
            type = name == "java.lang.String" ? Type::String : Type::Object;
            binary = array ? "[L" + name + ";" : name;
            at = end + 1;
            break;
        }
        default: return false;
    }
    if (array && type != Type::Object && type != Type::String) binary.assign(d.substr(start, at - start));
    return true;
}

// Fills the parameters and the return type of a record from its descriptor; loads the reference types.
Status describe(Backend* b, MemberRecord& r, std::string_view d) {
    Type t;
    bool array;
    std::string binary;
    auto fill = [&](Param& p) -> Status {
        p.type = t;
        p.array = array;
        if (t == Type::Void || (!array && t != Type::Object && t != Type::String)) return Status::Ok;
        Status s = Status::Ok;
        p.cls = class_named(b, binary, s);  // a primitive array's class too, so the most specific overload compares it
        if (array && t != Type::Object && t != Type::String) return p.cls == 0 ? s : Status::Ok;
        if (p.cls == 0) return s;
        if (array) {
            const std::string element = binary.substr(1);
            std::string component = element.front() == 'L' ? element.substr(1, element.size() - 2) : element;
            p.component = class_named(b, component, s);
            if (p.component == 0) return s;
            const std::uint32_t str = well_known(b, g_string_class, "java.lang.String");
            p.takes_string = str != 0 && (t == Type::String || b->assignable(class_at(str)->global, class_at(p.component)->global));
        } else {
            const std::uint32_t str = well_known(b, g_string_class, "java.lang.String");
            const std::uint32_t obj = well_known(b, g_object_class, "java.lang.Object");
            p.takes_string = t == Type::String || (str != 0 && b->assignable(class_at(str)->global, class_at(p.cls)->global));
            p.any_object = p.cls == obj;
        }
        return Status::Ok;
    };
    std::size_t at = 0;
    if (is_field(r.kind)) {
        if (!parse_type(d, at, t, array, binary, false) || at != d.size()) return fail(Status::BadArgument, "malformed field descriptor " + std::string(d));
        return fill(r.ret);
    }
    if (d.empty() || d[0] != '(') return fail(Status::BadArgument, "malformed method descriptor " + std::string(d));
    at = 1;
    r.count = 0;
    while (at < d.size() && d[at] != ')') {
        if (r.count == kMaxArguments) return fail(Status::BadArgument, "more than 16 parameters in " + std::string(d));
        if (!parse_type(d, at, t, array, binary, false)) return fail(Status::BadArgument, "malformed method descriptor " + std::string(d));
        if (const Status s = fill(r.params[r.count++]); s != Status::Ok) return s;
    }
    if (at >= d.size()) return fail(Status::BadArgument, "malformed method descriptor " + std::string(d));
    ++at;
    if (!parse_type(d, at, t, array, binary, true) || at != d.size()) return fail(Status::BadArgument, "malformed method descriptor " + std::string(d));
    if (r.kind == MemberKind::Constructor && (t != Type::Void || array)) return fail(Status::BadArgument, "a constructor descriptor returns V: " + std::string(d));
    return fill(r.ret);
}

std::string descriptor_key(std::uint32_t cls, MemberKind kind, std::string_view name, std::string_view descriptor) {
    std::string k = std::to_string(cls);
    k += ' ';
    k += static_cast<char>('0' + static_cast<int>(kind));
    k += ' ';
    k += name;
    k += ' ';
    k += descriptor;
    return k;
}

// Publishes a record under g_member_mutex; the member id.
Member add_member_locked(MemberRecord&& r, std::string key) {
    const std::uint32_t index = g_member_count.load(std::memory_order_relaxed);
    if (index >= kMemberBlock * kMemberBlocks) return 0;
    if (g_member_blocks[index / kMemberBlock].load(std::memory_order_relaxed) == nullptr)
        g_member_blocks[index / kMemberBlock].store(new MemberRecord[kMemberBlock], std::memory_order_release);
    g_member_blocks[index / kMemberBlock].load(std::memory_order_relaxed)[index % kMemberBlock] = std::move(r);
    g_member_count.store(index + 1, std::memory_order_release);
    g_by_descriptor.emplace(std::move(key), index + 1);
    return index + 1;
}

// The class entry a static member, constructor or class handle names; 0 with the error set.
std::uint32_t class_of_handle(Backend* b, Handle cls, Pin& pin, Status& s) {
    if (!pin.take(cls)) {
        s = fail(Status::Released, "a released or unknown handle");
        return 0;
    }
    if (!as_class(b, pin)) {
        s = fail(Status::BadArgument, "an object handle where a class handle is asked");
        return 0;
    }
    const std::uint32_t index = class_handle_index(b, pin);
    if (index == 0) s = fail(Status::Released, "a class handle of an earlier backend");
    return index;
}

Status member_by_descriptor(Backend* b, std::uint32_t cls, MemberKind kind, std::string_view name, std::string_view descriptor, Member& out) {
    std::string key = descriptor_key(cls, kind, name, descriptor);
    {
        std::lock_guard lock(g_member_mutex);
        if (auto it = g_by_descriptor.find(key); it != g_by_descriptor.end()) {
            out = it->second;
            return Status::Ok;
        }
    }
    MemberRecord r;
    r.cls = cls;
    r.kind = kind;
    r.descriptor = std::string(descriptor);
    if (const Status s = describe(b, r, descriptor); s != Status::Ok) return s;
    const std::string n(kind == MemberKind::Constructor ? "<init>" : name);
    r.id = b->lookup(class_at(cls)->global, kind, n.c_str(), r.descriptor.c_str());
    if (r.id == nullptr) {
        std::string c, m;
        (void)b->take_exception(c, m);
        return fail(Status::NoMember, class_at(cls)->name + " has no " + (is_static(kind) ? "static " : "") + n + " " + std::string(descriptor));
    }
    std::lock_guard lock(g_member_mutex);
    if (auto it = g_by_descriptor.find(key); it != g_by_descriptor.end()) {
        out = it->second;
        return Status::Ok;
    }
    out = add_member_locked(std::move(r), std::move(key));
    return out == 0 ? fail(Status::Full, "the member table is full") : Status::Ok;
}

// ---- the named cache ----

struct ArgKey {
    std::uint32_t type = 0;  // Value type with the array and null flags
    std::uint32_t cls = 0;   // an object argument's runtime class
};
struct NamedEntry {
    std::uint64_t hash = 0;
    std::uint32_t cls = 0;
    MemberKind kind = MemberKind::Method;
    std::uint32_t result = 0;
    std::uint32_t count = 0;
    ArgKey args[kMaxArguments];
    std::u16string name;
    Member member = 0;           // 0: a failed resolution, answered again without a listing
    Status status = Status::Ok;  // the failure's status and message
    std::string message;
};
struct NamedTable {
    std::uint32_t mask = 0;
    std::unique_ptr<std::atomic<NamedEntry*>[]> slots;
    std::uint32_t used = 0;
};
std::atomic<NamedTable*> g_named{nullptr};
std::vector<std::unique_ptr<NamedTable>> g_named_tables;   // every table published, kept until a reset
std::vector<std::unique_ptr<NamedEntry>> g_named_entries;  // under g_member_mutex

std::uint64_t mix(std::uint64_t h, std::uint64_t v) noexcept {
    h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
    return h;
}

std::uint64_t named_hash(std::uint32_t cls, MemberKind kind, std::u16string_view name, std::span<const ArgKey> args, std::uint32_t result) noexcept {
    std::uint64_t h = mix(cls, static_cast<std::uint64_t>(kind) << 32 | result);
    for (char16_t c : name) h = mix(h, c);
    for (const ArgKey& a : args) h = mix(h, static_cast<std::uint64_t>(a.type) << 32 | a.cls);
    return h;
}

bool named_equal(const NamedEntry& e, std::uint64_t hash, std::uint32_t cls, MemberKind kind, std::u16string_view name, std::span<const ArgKey> args,
                 std::uint32_t result) noexcept {
    if (e.hash != hash || e.cls != cls || e.kind != kind || e.result != result || e.count != args.size() || std::u16string_view(e.name) != name) return false;
    for (std::size_t i = 0; i < args.size(); ++i)
        if (e.args[i].type != args[i].type || e.args[i].cls != args[i].cls) return false;
    return true;
}

const NamedEntry* named_find(std::uint64_t hash, std::uint32_t cls, MemberKind kind, std::u16string_view name, std::span<const ArgKey> args, std::uint32_t result) noexcept {
    const NamedTable* t = g_named.load(std::memory_order_acquire);
    if (t == nullptr) return nullptr;
    for (std::uint32_t i = static_cast<std::uint32_t>(hash) & t->mask;; i = (i + 1) & t->mask) {
        const NamedEntry* e = t->slots[i].load(std::memory_order_acquire);
        if (e == nullptr) return nullptr;
        if (named_equal(*e, hash, cls, kind, name, args, result)) return e;
    }
}

void named_insert_locked(std::unique_ptr<NamedEntry> entry) {
    NamedTable* t = g_named.load(std::memory_order_relaxed);
    auto place = [](NamedTable& table, NamedEntry* e) {
        for (std::uint32_t i = static_cast<std::uint32_t>(e->hash) & table.mask;; i = (i + 1) & table.mask)
            if (table.slots[i].load(std::memory_order_relaxed) == nullptr) {
                table.slots[i].store(e, std::memory_order_release);
                ++table.used;
                return;
            }
    };
    if (t == nullptr || (t->used + 1) * 2 > t->mask + 1) {
        auto grown = std::make_unique<NamedTable>();
        const std::uint32_t size = t == nullptr ? 64 : (t->mask + 1) * 2;
        grown->mask = size - 1;
        grown->slots = std::make_unique<std::atomic<NamedEntry*>[]>(size);
        for (std::uint32_t i = 0; i < size; ++i) grown->slots[i].store(nullptr, std::memory_order_relaxed);
        for (const auto& e : g_named_entries) place(*grown, e.get());
        t = grown.get();
        g_named_tables.push_back(std::move(grown));
        g_named.store(t, std::memory_order_release);
    }
    place(*t, entry.get());
    g_named_entries.push_back(std::move(entry));
}

void reset_members() noexcept {
    std::lock_guard lock(g_member_mutex);
    const std::uint32_t n = g_member_count.load();
    for (std::uint32_t i = 0; i < n; ++i) g_member_blocks[i / kMemberBlock].load()[i % kMemberBlock] = MemberRecord{};
    g_member_count.store(0);
    g_by_descriptor.clear();
    g_named.store(nullptr);
    g_named_entries.clear();
    g_named_tables.clear();
}

// ---- text ----

// UTF-8 into UTF-16 at the end of `out`; false on invalid UTF-8.
bool widen(std::string_view s, std::vector<char16_t>& out) {
    for (std::size_t i = 0; i < s.size();) {
        const auto c0 = static_cast<unsigned char>(s[i]);
        char32_t c = 0;
        std::size_t n = 0;
        if (c0 < 0x80) c = c0, n = 1;
        else if ((c0 & 0xE0) == 0xC0) c = c0 & 0x1F, n = 2;
        else if ((c0 & 0xF0) == 0xE0) c = c0 & 0x0F, n = 3;
        else if ((c0 & 0xF8) == 0xF0) c = c0 & 0x07, n = 4;
        else return false;
        if (i + n > s.size()) return false;
        for (std::size_t k = 1; k < n; ++k) {
            const auto ck = static_cast<unsigned char>(s[i + k]);
            if ((ck & 0xC0) != 0x80) return false;
            c = (c << 6) | (ck & 0x3F);
        }
        if ((n == 2 && c < 0x80) || (n == 3 && c < 0x800) || (n == 4 && c < 0x10000) || c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) return false;
        if (c >= 0x10000) {
            c -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (c >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (c & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(c));
        }
        i += n;
    }
    return true;
}

std::string narrow(std::u16string_view s) {
    Result r;
    r.value = Value::string(s);
    return r.as_utf8();
}

// ---- argument and result transfer ----

const char* type_name(Type t) {
    switch (t) {
        case Type::Void: return "void";
        case Type::Boolean: return "boolean";
        case Type::Byte: return "byte";
        case Type::Char: return "char";
        case Type::Short: return "short";
        case Type::Int: return "int";
        case Type::Long: return "long";
        case Type::Float: return "float";
        case Type::Double: return "double";
        case Type::String: return "String";
        case Type::Object: return "Object";
    }
    return "?";
}

std::size_t element_size(Type t) {
    switch (t) {
        case Type::Boolean: case Type::Byte: return 1;
        case Type::Char: case Type::Short: return 2;
        case Type::Int: case Type::Float: return 4;
        default: return 8;
    }
}

// The locals and pins one call holds; released when it ends, on every path.
struct CallFrame {
    Backend* b = nullptr;
    Ref locals[kMaxArguments * 2 + 2] = {};
    std::uint32_t local_count = 0;
    Pin pins[kMaxArguments + 1];
    ~CallFrame() {
        for (std::uint32_t i = 0; i < local_count; ++i)
            if (locals[i] != nullptr) b->delete_local(locals[i]);
    }
    void keep(Ref r) noexcept {
        if (r != nullptr) locals[local_count++] = r;
    }
};

// Whether the argument fits the parameter (manual 04, "Naming a member").
bool fits(Backend* b, const Param& p, const Value& v, const Pin* pin) {
    const Type t = v.element();
    const bool null = v.is_null();
    if (!p.array && p.type != Type::Object && p.type != Type::String) return !v.is_array() && !null && t == p.type;
    if (null) return t == Type::String || t == Type::Object || v.is_array();
    if (!v.is_array()) {
        if (p.array) return false;
        if (t == Type::String) return p.takes_string;
        if (t != Type::Object) return false;
        return p.any_object || (pin != nullptr && b->instance_of(pin->ref(), class_at(p.cls)->global));
    }
    if (p.array) {
        if (p.type != Type::Object && p.type != Type::String) return t == p.type;
        if (t == Type::String) return p.takes_string;
        if (t != Type::Object) return false;
        const auto* handles = static_cast<const Handle*>(v.data);
        for (std::uint32_t i = 0; i < v.count; ++i) {
            if (handles[i] == 0) continue;
            Pin e;
            if (!e.take(handles[i]) || !b->instance_of(e.ref(), class_at(p.component)->global)) return false;
        }
        return true;
    }
    if (p.any_object) return true;  // an array where Object is asked
    return false;
}

Status to_string_ref(Backend* b, const Value& v, CallFrame& f, Ref& out) {
    if (v.is_null()) {
        out = nullptr;
        return Status::Ok;
    }
    const char16_t* text = static_cast<const char16_t*>(v.data);
    std::int32_t length = static_cast<std::int32_t>(v.count);
    if ((v.type & Value::kUtf16) == 0) {
        std::vector<char16_t>& wide = thread_state().text;
        wide.clear();
        if (!widen({static_cast<const char*>(v.data), v.count}, wide)) return fail(Status::BadArgument, "a string argument is not valid UTF-8");
        const std::size_t n = wide.size();
        text = wide.data();
        length = static_cast<std::int32_t>(n);
    }
    out = b->new_string(text, length);
    if (out == nullptr) return fail(Status::Exception, "Java could not make a string argument");
    f.keep(out);
    return Status::Ok;
}

Status to_slot(Backend* b, const Param& p, const Value& v, Pin* pin, CallFrame& f, Slot& slot) {
    slot.j = 0;
    if (!p.array && p.type != Type::Object && p.type != Type::String) {
        switch (p.type) {
            case Type::Boolean: slot.z = v.bits != 0 ? 1 : 0; break;
            case Type::Byte: slot.b = static_cast<std::int8_t>(v.bits); break;
            case Type::Char: slot.c = static_cast<char16_t>(v.bits); break;
            case Type::Short: slot.s = static_cast<std::int16_t>(v.bits); break;
            case Type::Int: slot.i = static_cast<std::int32_t>(v.bits); break;
            case Type::Long: slot.j = static_cast<std::int64_t>(v.bits); break;
            case Type::Float: slot.f = std::bit_cast<float>(static_cast<std::uint32_t>(v.bits)); break;
            case Type::Double: slot.d = std::bit_cast<double>(v.bits); break;
            default: break;
        }
        return Status::Ok;
    }
    if (v.is_null()) {
        slot.l = nullptr;
        return Status::Ok;
    }
    if (v.count > 0x7FFFFFFFu) return fail(Status::BadArgument, "an argument longer than 2^31 - 1 elements");
    const Type t = v.element();
    if (!v.is_array()) {
        if (t == Type::String) return to_string_ref(b, v, f, slot.l);
        slot.l = pin->ref();
        return Status::Ok;
    }
    const auto n = static_cast<std::int32_t>(v.count);
    if (t == Type::String || t == Type::Object) {
        const std::uint32_t component = p.component != 0 ? p.component : well_known(b, t == Type::String ? g_string_class : g_object_class, t == Type::String ? "java.lang.String" : "java.lang.Object");
        if (component == 0) return fail(Status::NoClass, "the element class of an array argument is not found");
        Ref array = b->new_array(Type::Object, n, class_at(component)->global);
        if (array == nullptr) return fail(Status::Exception, "Java could not make an array argument");
        f.keep(array);
        for (std::int32_t i = 0; i < n; ++i) {
            if (t == Type::String) {
                Ref s = nullptr;
                if (const Status st = to_string_ref(b, static_cast<const Value*>(v.data)[i], f, s); st != Status::Ok) return st;
                b->set_array_element(array, i, s);
                if (s != nullptr) {
                    b->delete_local(s);
                    f.locals[--f.local_count] = nullptr;
                }
            } else {
                const Handle h = static_cast<const Handle*>(v.data)[i];
                Pin e;
                if (h != 0 && !e.take(h)) return fail(Status::Released, "a released handle in an object array argument");
                b->set_array_element(array, i, h == 0 ? nullptr : e.ref());
            }
            std::string c, m;
            if (b->take_exception(c, m)) {
                g_exceptions.fetch_add(1, std::memory_order_relaxed);
                return fail(Status::Exception, m, c);
            }
        }
        slot.l = array;
        return Status::Ok;
    }
    Ref array = b->new_array(t, n, nullptr);
    if (array == nullptr) return fail(Status::Exception, "Java could not make an array argument");
    f.keep(array);
    if (n > 0) b->set_region(array, t, n, v.data);
    slot.l = array;
    return Status::Ok;
}

unsigned char* scratch(std::size_t bytes) {
    ThreadState& state = thread_state();
    std::vector<unsigned char>& s = state.result;
    if (s.size() < bytes) s.resize(bytes);
    state.account();
    return s.data();
}

// A string object into the scratch at `offset`; the scratch may move.
std::size_t read_string(Backend* b, Ref s, std::size_t offset, std::uint32_t& length) {
    const std::int32_t n = b->string_length(s);
    length = n > 0 ? static_cast<std::uint32_t>(n) : 0;
    const std::size_t at = (offset + 1) & ~std::size_t{1};
    scratch(at + length * sizeof(char16_t));
    if (length > 0) b->string_region(s, n, reinterpret_cast<char16_t*>(thread_state().result.data() + at));
    return at;
}

// Converts a call's result object (a local) into `out`; deletes the local.
// A named call may ask a String result as an object or a CharSequence as a string; Discard makes no handle and no copy.
enum class Ask : std::uint8_t { Natural, Object, String, Discard };

// exact: the object's own class index where it is known without asking (a constructor's object), else 0.
Status from_object(Backend* b, const Param& r, Ref local, Ask ask, Result& out, std::uint32_t exact = 0) {
    if (ask == Ask::Discard) {
        if (local != nullptr) b->delete_local(local);
        out.value = Value{};
        return Status::Ok;
    }
    if (local == nullptr) {
        out.value = Value::null(r.array ? r.type : (ask == Ask::Object ? Type::Object : ask == Ask::String ? Type::String : r.type), r.array);
        return Status::Ok;
    }
    struct Drop {
        Backend* b;
        Ref r;
        ~Drop() { b->delete_local(r); }
    } drop{b, local};
    if (!r.array && r.type == Type::Object && ask == Ask::String) {
        const std::uint32_t str = well_known(b, g_string_class, "java.lang.String");
        if (str == 0 || !b->instance_of(local, class_at(str)->global)) return fail(Status::BadArgument, "the result is a CharSequence that is no String; ask for an object");
    } else if (!r.array && (r.type == Type::Object || ask == Ask::Object)) {
        Handle h = 0;
        if (const Status s = allocate(b, b->new_global(local), exact, false, h); s != Status::Ok) return s;
        out.value = Value::object(h);
        return Status::Ok;
    }
    if (!r.array) {
        std::uint32_t length = 0;
        const std::size_t at = read_string(b, local, 0, length);
        out.value = {static_cast<std::uint32_t>(Type::String) | Value::kUtf16, length, 0, thread_state().result.data() + at};
        return Status::Ok;
    }
    const std::int32_t n = std::max(b->array_length(local), 0);
    const auto count = static_cast<std::uint32_t>(n);
    if (r.type != Type::Object && r.type != Type::String) {
        unsigned char* data = scratch(count * element_size(r.type) + 1);
        if (n > 0) b->get_region(local, r.type, n, data);
        out.value = {static_cast<std::uint32_t>(r.type) | Value::kArray, count, 0, data};
        return Status::Ok;
    }
    if (r.type == Type::Object) {
        scratch(count * sizeof(Handle) + 1);
        for (std::int32_t i = 0; i < n; ++i) {
            Ref e = b->array_element(local, i);
            Handle h = 0;
            if (e != nullptr) {
                const Status s = allocate(b, b->new_global(e), 0, false, h);
                b->delete_local(e);
                if (s != Status::Ok) {
                    auto* done = reinterpret_cast<Handle*>(thread_state().result.data());
                    for (std::int32_t k = 0; k < i; ++k) release(done[k]);
                    return s;
                }
            }
            std::memcpy(thread_state().result.data() + static_cast<std::size_t>(i) * sizeof(Handle), &h, sizeof h);
        }
        out.value = {static_cast<std::uint32_t>(Type::Object) | Value::kArray, count, 0, thread_state().result.data()};
        return Status::Ok;
    }
    // strings: the views first, then the texts behind them; offsets until the scratch stops moving
    std::size_t at = count * sizeof(Value);
    scratch(at + 1);
    for (std::int32_t i = 0; i < n; ++i) {
        Ref e = b->array_element(local, i);
        Value v = Value::null(Type::String);
        if (e != nullptr) {
            std::uint32_t length = 0;
            const std::size_t where = read_string(b, e, at, length);
            b->delete_local(e);
            v = {static_cast<std::uint32_t>(Type::String) | Value::kUtf16, length, where, nullptr};
            at = where + length * sizeof(char16_t);
        }
        std::memcpy(thread_state().result.data() + static_cast<std::size_t>(i) * sizeof(Value), &v, sizeof v);
    }
    auto* views = reinterpret_cast<Value*>(thread_state().result.data());
    for (std::uint32_t i = 0; i < count; ++i)
        if (!views[i].is_null()) {
            views[i].data = thread_state().result.data() + views[i].bits;
            views[i].bits = 0;
        }
    out.value = {static_cast<std::uint32_t>(Type::String) | Value::kArray, count, 0, views};
    return Status::Ok;
}

Status from_slot(Backend* b, const Param& r, Slot s, Ask ask, Result& out) {
    if (r.array || r.type == Type::Object || r.type == Type::String) return from_object(b, r, s.l, ask, out);
    if (ask == Ask::Discard) {
        out.value = Value{};
        return Status::Ok;
    }
    switch (r.type) {
        case Type::Void: out.value = Value{}; break;
        case Type::Boolean: out.value = Value::boolean(s.z != 0); break;
        case Type::Byte: out.value = Value::byte(s.b); break;
        case Type::Char: out.value = Value::character(s.c); break;
        case Type::Short: out.value = Value::short_(s.s); break;
        case Type::Int: out.value = Value::int_(s.i); break;
        case Type::Long: out.value = Value::long_(s.j); break;
        case Type::Float: out.value = Value::float_(s.f); break;
        case Type::Double: out.value = Value::double_(s.d); break;
        default: break;
    }
    return Status::Ok;
}

Type slot_type(const Param& p) { return p.array || p.type == Type::String ? Type::Object : p.type; }

bool check_exception(Backend* b) {
    std::string c, m;
    if (!b->take_exception(c, m)) return false;
    g_exceptions.fetch_add(1, std::memory_order_relaxed);
    (void)fail(Status::Exception, std::move(m), std::move(c));
    return true;
}

void note_frame() noexcept {
    const std::uint64_t frame = core::current_frame();
    ThreadState& state = thread_state();
    if (frame == state.last_frame || !core::profiler_recording()) return;
    state.last_frame = frame;
    core::counter("java.handles", "platform", g_live.load(std::memory_order_relaxed));
    core::counter("java.calls", "platform", static_cast<std::int64_t>(g_calls.load(std::memory_order_relaxed)));
}

// The time inside Java: the zone java.call and Stats::java_ns from one pair of clock reads, taken only while the profiler records.
struct Timed {
    core::Nanoseconds start = core::profiler_recording() ? core::now() : -1;
    Timed() = default;
    Timed(const Timed&) = delete;
    Timed& operator=(const Timed&) = delete;
    ~Timed() {
        if (start < 0) return;
        const core::Nanoseconds end = core::now();
        core::record_zone("java.call", "platform", start, end);
        g_java_ns.fetch_add(end - start, std::memory_order_relaxed);
    }
};

// A receiver's class index, found once per handle: its class compared with the member's and the one it accepted last, else looked up.
std::uint32_t receiver_class(Backend* b, const MemberRecord& r, const Pin& pin) {
    if (const std::uint32_t known = object_class_index(pin); known != 0) return known;
    Ref local = b->object_class(pin.ref());
    if (local == nullptr) return 0;
    const std::uint32_t accepted = r.receiver.index.load(std::memory_order_acquire);
    const std::uint32_t index = b->same(local, class_at(r.cls)->global)                        ? r.cls
                                : accepted != 0 && b->same(local, class_at(accepted)->global) ? accepted
                                                                                               : class_of_ref(b, local);
    b->delete_local(local);
    if (index != 0) store_object_class(pin, index);
    return index;
}

// Pins the target of a member and answers the reference the JNI call takes; an instance member's receiver must be of its class.
Status target_of(Backend* b, const MemberRecord& r, Handle target, Pin& pin, Ref& out) {
    if (is_static(r.kind) || r.kind == MemberKind::Constructor) {
        if (target != 0) {
            if (!pin.take(target)) return fail(Status::Released, "a released or unknown handle");
            if (!as_class(b, pin)) return fail(Status::BadArgument, "an object handle where a class handle is asked");
        }
        out = class_at(r.cls)->global;
        return Status::Ok;
    }
    if (target == 0) return fail(Status::BadArgument, "a null target for an instance member");
    if (!pin.take(target)) return fail(Status::Released, "a released or unknown handle");
    const std::uint32_t known = pin.is_class() ? 0 : receiver_class(b, r, pin);
    if (known == 0 || (known != r.cls && known != r.receiver.index.load(std::memory_order_acquire))) {
        if (!b->instance_of(pin.ref(), class_at(r.cls)->global))
            return fail(Status::BadArgument, "the receiver is no " + class_at(r.cls)->name + " (" + r.descriptor + ")");
        if (known != 0) r.receiver.index.store(known, std::memory_order_release);
    }
    out = pin.ref();
    return Status::Ok;
}

// One call by member in its parts, in order; the report's --java-cost-parts times each prefix of them.
struct CallParts {
    Backend* b = nullptr;
    const MemberRecord* r = nullptr;
    CallFrame f;
    Ref on = nullptr;
    Slot slots[kMaxArguments];
};

// The member's checks and the receiver pinned.
Status pin_part(CallParts& c, Member method, Handle target, std::span<const Value> args) noexcept {
    c.f.b = c.b;
    c.r = member_at(method);
    if (c.r == nullptr) return fail(Status::Released, "an unknown member");
    if (is_field(c.r->kind)) return fail(Status::BadArgument, "a field where a method is asked");
    if (args.size() != c.r->count) return fail(Status::BadArgument, std::to_string(args.size()) + " arguments for " + c.r->descriptor);
    note_frame();
    g_calls.fetch_add(1, std::memory_order_relaxed);
    return target_of(c.b, *c.r, target, c.f.pins[kMaxArguments], c.on);
}

Status arguments_part(CallParts& c, std::span<const Value> args) noexcept {
    for (std::uint32_t i = 0; i < c.r->count; ++i) {
        const Value& v = args[i];
        Pin* pin = nullptr;
        if (v.element() == Type::Object && !v.is_array() && !v.is_null()) {
            pin = &c.f.pins[i];
            if (!pin->take(v.bits)) return fail(Status::Released, "argument " + std::to_string(i + 1) + " is a released handle");
        }
        if (!fits(c.b, c.r->params[i], v, pin))
            return fail(Status::BadArgument, "argument " + std::to_string(i + 1) + " (" + type_name(v.element()) + (v.is_array() ? "[]" : "") + ") does not fit " + c.r->descriptor);
        if (const Status s = to_slot(c.b, c.r->params[i], v, pin, c.f, c.slots[i]); s != Status::Ok) return check_exception(c.b) ? Status::Exception : s;  // nothing stays pending
    }
    return Status::Ok;
}

bool object_result(const MemberRecord& r) { return r.kind == MemberKind::Constructor || slot_type(r.ret) == Type::Object; }

Status invoke_part(CallParts& c, Slot& result) noexcept {
    const Timed timed;
    result = c.b->invoke(c.r->id, c.r->kind, c.on, c.r->kind == MemberKind::Constructor ? Type::Object : slot_type(c.r->ret), c.slots);
    if (!check_exception(c.b)) return Status::Ok;
    if (object_result(*c.r)) c.b->delete_local(result.l);
    return Status::Exception;
}

Status result_part(CallParts& c, const Slot& result, Ask ask, Result& out) noexcept {
    if (c.r->kind == MemberKind::Constructor) {
        if (result.l == nullptr) return fail(Status::Exception, "the constructor answered null");
        Param object;
        object.type = Type::Object;
        return from_object(c.b, object, result.l, Ask::Object, out, c.r->cls);
    }
    return from_slot(c.b, c.r->ret, result, ask, out);
}

Status call_impl(Member method, Handle target, std::span<const Value> args, Result& out, Ask ask) noexcept {
    out.value = Value{};
    CallParts c;
    c.b = ready();
    if (c.b == nullptr) return not_available();
    if (const Status s = pin_part(c, method, target, args); s != Status::Ok) return s;
    if (const Status s = arguments_part(c, args); s != Status::Ok) return s;
    Slot result;
    if (const Status s = invoke_part(c, result); s != Status::Ok) return s;
    return result_part(c, result, ask, out);
}

Status field_impl(Member field, Handle target, const Value* set, Result* get, Ask ask) noexcept {
    if (get != nullptr) get->value = Value{};
    Backend* b = ready();
    if (b == nullptr) return not_available();
    const MemberRecord* r = member_at(field);
    if (r == nullptr) return fail(Status::Released, "an unknown member");
    if (!is_field(r->kind)) return fail(Status::BadArgument, "a method where a field is asked");
    note_frame();
    g_calls.fetch_add(1, std::memory_order_relaxed);
    CallFrame f;
    f.b = b;
    Ref on = nullptr;
    if (const Status s = target_of(b, *r, target, f.pins[kMaxArguments], on); s != Status::Ok) return s;
    if (set != nullptr) {
        Pin* pin = nullptr;
        if (set->element() == Type::Object && !set->is_array() && !set->is_null()) {
            pin = &f.pins[0];
            if (!pin->take(set->bits)) return fail(Status::Released, "the value is a released handle");
        }
        if (!fits(b, r->ret, *set, pin)) return fail(Status::BadArgument, std::string("a ") + type_name(set->element()) + (set->is_array() ? "[]" : "") + " value does not fit " + r->descriptor);
        Slot slot;
        if (const Status s = to_slot(b, r->ret, *set, pin, f, slot); s != Status::Ok) return check_exception(b) ? Status::Exception : s;
        const Timed timed;
        b->set_field(r->id, is_static(r->kind), on, slot_type(r->ret), slot);
        return check_exception(b) ? Status::Exception : Status::Ok;
    }
    Slot value;
    {
        const Timed timed;
        value = b->get_field(r->id, is_static(r->kind), on, slot_type(r->ret));
    }
    if (check_exception(b)) return Status::Exception;
    return from_slot(b, r->ret, value, ask, *get);
}

// A failed resolution in the cache: the same call answers again without listing the class.
Status remember_failure(std::uint64_t hash, std::uint32_t cls, MemberKind kind, std::u16string_view name16, std::span<const ArgKey> keys, std::uint32_t result, Status status,
                        const std::string& message) {
    auto e = std::make_unique<NamedEntry>();
    e->hash = hash;
    e->cls = cls;
    e->kind = kind;
    e->result = result;
    e->count = static_cast<std::uint32_t>(keys.size());
    std::copy(keys.begin(), keys.end(), e->args);
    e->name = std::u16string(name16);
    e->status = status;
    e->message = message;
    {
        std::lock_guard lock(g_member_mutex);
        if (named_find(hash, cls, kind, name16, keys, result) == nullptr) named_insert_locked(std::move(e));
    }
    return fail(status, message);
}

// The member of a name that these arguments fit, under the resolution rules of manual 04 "Naming a member".
Status resolve(Backend* b, std::uint32_t cls, MemberKind kind, std::u16string_view name16, std::span<const Value> args, std::span<const ArgKey> keys,
               std::uint32_t result, Member& out) {
    const std::uint64_t hash = named_hash(cls, kind, name16, keys, result);
    if (const NamedEntry* hit = named_find(hash, cls, kind, name16, keys, result)) {
        out = hit->member;
        return out != 0 ? Status::Ok : fail(hit->status, hit->message);
    }
    const std::string name = narrow(name16);
    ClassEntry* entry = class_at(cls);
    std::vector<Listed> listed;
    const std::string listing_key = std::to_string(static_cast<int>(kind)) + name;
    bool listed_before = false;
    {
        std::lock_guard lock(g_class_mutex);
        if (auto it = entry->listings.find(listing_key); it != entry->listings.end()) {
            listed = it->second;
            listed_before = true;
        }
    }
    if (!listed_before) {
        if (!b->members(entry->global, kind, kind == MemberKind::Constructor ? std::string_view() : std::string_view(name), listed)) {
            std::string c, m;
            (void)b->take_exception(c, m);
            listed.clear();
        }
        std::lock_guard lock(g_class_mutex);
        entry->listings[listing_key] = listed;
    }
    g_resolutions.fetch_add(1, std::memory_order_relaxed);
    Error saved = thread_state().error;
    const Type asked = static_cast<Type>(result & Value::kTypeMask);
    const bool asked_array = (result & Value::kArray) != 0;
    std::vector<MemberRecord> fit;
    std::vector<std::string> fit_descriptors;
    Pin pins[kMaxArguments];
    for (std::size_t i = 0; i < args.size(); ++i)
        if (args[i].element() == Type::Object && !args[i].is_array() && !args[i].is_null() && !pins[i].take(args[i].bits))
            return fail(Status::Released, "argument " + std::to_string(i + 1) + " is a released handle");
    for (const Listed& l : listed) {
        if (l.is_static != is_static(kind)) continue;
        MemberRecord r;
        r.cls = cls;
        r.kind = kind;
        r.id = l.id;
        r.descriptor = l.descriptor;
        if (describe(b, r, l.descriptor) != Status::Ok) continue;
        if (!is_field(kind) && r.count != args.size()) continue;
        bool ok = true;
        for (std::size_t i = 0; ok && i < args.size() && !is_field(kind); ++i) ok = fits(b, r.params[i], args[i], pins[i].ref() != nullptr ? &pins[i] : nullptr);
        if (!ok) continue;
        if (asked != Type::Void && kind != MemberKind::Constructor) {
            const Param& rt = r.ret;
            bool match = false;
            if (asked_array) match = rt.array && (rt.type == asked || (asked == Type::Object && (rt.type == Type::Object || rt.type == Type::String)));
            else if (asked == Type::Object) match = rt.array || rt.type == Type::Object || rt.type == Type::String;
            else if (asked == Type::String) match = !rt.array && (rt.type == Type::String || (rt.type == Type::Object && rt.takes_string && rt.cls != well_known(b, g_object_class, "java.lang.Object")));
            else match = !rt.array && rt.type == asked;
            if (!match) continue;
        }
        fit_descriptors.push_back(l.descriptor);
        fit.push_back(std::move(r));
    }
    thread_state().error = std::move(saved);
    if (fit.empty()) {
        std::string m = class_at(cls)->name + " has no public " + (is_static(kind) ? "static " : "") + (kind == MemberKind::Constructor ? std::string("constructor") : name) + " that takes these arguments";
        if (!listed.empty()) {
            m += "; candidates:";
            for (const Listed& l : listed) m += " " + l.descriptor;
        }
        return remember_failure(hash, cls, kind, name16, keys, result, Status::NoMember, m);
    }
    // the most specific: every parameter assignable to the matching parameter of each other candidate
    // identical parameters (a bridge method beside its covariant original): the more specific return type
    auto more_specific = [&](const MemberRecord& a, const MemberRecord& c) {
        bool same = true;
        for (std::uint32_t i = 0; i < a.count; ++i) {
            const Param& x = a.params[i];
            const Param& y = c.params[i];
            if (x.type == y.type && x.array == y.array && x.cls == y.cls) continue;
            same = false;
            if (x.cls == 0 || y.cls == 0) return false;
            if (!b->assignable(class_at(x.cls)->global, class_at(y.cls)->global)) return false;
        }
        if (!same || (a.ret.type == c.ret.type && a.ret.array == c.ret.array && a.ret.cls == c.ret.cls)) return true;
        return a.ret.cls != 0 && c.ret.cls != 0 && b->assignable(class_at(a.ret.cls)->global, class_at(c.ret.cls)->global);
    };
    std::size_t best = fit.size();
    for (std::size_t i = 0; i < fit.size(); ++i) {
        bool all = true;
        for (std::size_t k = 0; k < fit.size() && all; ++k)
            if (k != i && !more_specific(fit[i], fit[k])) all = false;
        if (all) {
            best = i;
            break;
        }
    }
    if (best == fit.size()) {
        std::string m = "several " + (kind == MemberKind::Constructor ? std::string("constructors") : name) + " of " + class_at(cls)->name + " fit; give the descriptor:";
        for (const std::string& d : fit_descriptors) m += " " + d;
        return remember_failure(hash, cls, kind, name16, keys, result, Status::Ambiguous, m);
    }
    std::string key = descriptor_key(cls, kind, kind == MemberKind::Constructor ? std::string_view() : std::string_view(name), fit[best].descriptor);
    std::lock_guard lock(g_member_mutex);
    if (auto it = g_by_descriptor.find(key); it != g_by_descriptor.end()) out = it->second;
    else out = add_member_locked(std::move(fit[best]), std::move(key));
    if (out == 0) return fail(Status::Full, "the member table is full");
    auto e = std::make_unique<NamedEntry>();
    e->hash = hash;
    e->cls = cls;
    e->kind = kind;
    e->result = result;
    e->count = static_cast<std::uint32_t>(keys.size());
    std::copy(keys.begin(), keys.end(), e->args);
    e->name = std::u16string(name16);
    e->member = out;
    if (named_find(hash, cls, kind, name16, keys, result) == nullptr) named_insert_locked(std::move(e));
    return Status::Ok;
}

// The class a named call resolves against; pins nothing past the return.
Status named_class(Backend* b, Handle target, MemberKind kind, std::uint32_t& cls) {
    Pin pin;
    if (!pin.take(target)) return fail(Status::Released, "a released or unknown handle");
    if (is_static(kind) || kind == MemberKind::Constructor) {
        if (!as_class(b, pin)) return fail(Status::BadArgument, "an object handle where a class handle is asked");
        cls = class_handle_index(b, pin);
    } else {
        cls = runtime_class(b, pin);
    }
    return cls == 0 ? fail(Status::Released, "the handle's class is not known") : Status::Ok;
}

Status arg_keys(Backend* b, std::span<const Value> args, ArgKey* keys) {
    if (args.size() > kMaxArguments) return fail(Status::BadArgument, "more than 16 arguments");
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Value& v = args[i];
        keys[i].type = v.type & (Value::kTypeMask | Value::kArray | Value::kNull);
        keys[i].cls = 0;
        if (v.element() == Type::Object && !v.is_array() && !v.is_null()) {
            Pin pin;
            if (!pin.take(v.bits)) return fail(Status::Released, "argument " + std::to_string(i + 1) + " is a released handle");
            keys[i].cls = runtime_class(b, pin);
        } else if (v.element() == Type::Object && v.is_array() && !v.is_null()) {
            std::uint32_t mixed = 0x811C9DC5u;  // the element classes of an object array, so other elements resolve again
            const auto* handles = static_cast<const Handle*>(v.data);
            for (std::uint32_t k = 0; k < v.count; ++k) {
                Pin e;
                const std::uint32_t c = handles[k] != 0 && e.take(handles[k]) ? runtime_class(b, e) : 0;
                mixed = (mixed ^ c) * 0x01000193u;
            }
            keys[i].cls = mixed;
        }
    }
    return Status::Ok;
}

// ---- callbacks ----

struct CallbackSlot {
    CallbackFn fn = nullptr;
    void* user = nullptr;
    Delivery delivery = Delivery::Frame;
    std::uint32_t state = kFree;
    std::uint32_t generation = 1;
    std::uint32_t running = 0;
    std::uint32_t frees = 0;
};
constexpr std::uint32_t kCallbackBlock = 256, kCallbackBlocks = kMaxCallbacks / kCallbackBlock;
std::unique_ptr<CallbackSlot[]> g_callback_blocks[kCallbackBlocks];  // under g_callback_mutex, never moved
// never destroyed: a Java thread may still be in a callback when the process ends
std::mutex& g_callback_mutex = *new std::mutex;
std::condition_variable& g_callback_done = *new std::condition_variable;
std::vector<std::uint32_t> g_free_callbacks;
std::uint32_t g_next_callback = 0;
std::atomic<std::uint32_t> g_callbacks{0};
std::atomic<std::uint64_t> g_callback_calls{0}, g_callback_drops{0};

CallbackSlot* callback_at(std::uint32_t index) noexcept {  // under the mutex
    return index < g_next_callback ? &g_callback_blocks[index / kCallbackBlock][index % kCallbackBlock] : nullptr;
}

CallbackSlot* live_callback(std::uint64_t id, std::uint32_t& index) noexcept {  // under the mutex
    const auto i = static_cast<std::uint32_t>(id & 0xFFFFFFFFu);
    CallbackSlot* s = i == 0 ? nullptr : callback_at(i - 1);
    if (s == nullptr || s->state != kLive || s->generation != static_cast<std::uint32_t>(id >> 32)) return nullptr;
    index = i - 1;
    return s;
}

void free_callback_locked(CallbackSlot& s, std::uint32_t index) {
    s.state = kFree;
    s.fn = nullptr;
    s.user = nullptr;
    ++s.frees;
    g_free_callbacks.push_back(index);
}

// The handler runs of a thread, innermost first: drop_callback from inside a run does not wait for it.
struct Running {
    std::uint64_t id = 0;
    const Running* outer = nullptr;
};
constinit thread_local const Running* t_running = nullptr;

bool inside(std::uint64_t id) noexcept {
    for (const Running* r = t_running; r != nullptr; r = r->outer)
        if (r->id == id) return true;
    return false;
}

struct Entered {
    CallbackFn fn = nullptr;
    void* user = nullptr;
    Delivery delivery = Delivery::Frame;
    std::uint32_t index = 0;
};

// Counts a run of a live callback, so a drop waits for it; false for a dropped or unknown id.
bool enter(std::uint64_t id, Entered& out) noexcept {
    std::lock_guard lock(g_callback_mutex);
    CallbackSlot* s = live_callback(id, out.index);
    if (s == nullptr) return false;
    out.fn = s->fn;
    out.user = s->user;
    out.delivery = s->delivery;
    ++s->running;
    return true;
}

void leave(std::uint32_t index) noexcept {
    {
        std::lock_guard lock(g_callback_mutex);
        CallbackSlot& s = *callback_at(index);
        if (--s.running == 0 && s.state == kDead) free_callback_locked(s, index);
    }
    g_callback_done.notify_all();
}

// One invocation: its arguments as Values over the payload behind the header.
struct CallBlock {
    CallBlock* next = nullptr;
    std::size_t capacity = 0;
    std::uint64_t callback = 0;
    const char16_t* method = nullptr;
    const Value* args = nullptr;
    std::uint32_t method_length = 0;
    std::uint32_t count = 0;
};
constexpr std::size_t kCallBlockBytes = 256;
constexpr std::uint32_t kPooledBlocks = 64;
std::mutex g_pool_mutex;
CallBlock* g_pool = nullptr;
std::uint32_t g_pooled = 0;
bool g_pool_made = false;

unsigned char* payload(CallBlock* b) noexcept { return reinterpret_cast<unsigned char*>(b + 1); }

CallBlock* heap_block(std::size_t bytes) noexcept {
    void* m = std::malloc(sizeof(CallBlock) + bytes);
    if (m == nullptr) return nullptr;
    auto* b = new (m) CallBlock{};
    b->capacity = bytes;
    return b;
}

void free_block(CallBlock* b) noexcept {
    if (b->capacity == kCallBlockBytes) {
        std::lock_guard lock(g_pool_mutex);
        if (g_pooled < kPooledBlocks) {
            b->next = g_pool;
            g_pool = b;
            ++g_pooled;
            return;
        }
    }
    std::free(b);
}

CallBlock* new_block(std::size_t bytes) noexcept {
    if (bytes <= kCallBlockBytes) {
        std::lock_guard lock(g_pool_mutex);
        if (!g_pool_made) {
            g_pool_made = true;
            for (std::uint32_t i = 0; i < kPooledBlocks; ++i)
                if (CallBlock* b = heap_block(kCallBlockBytes)) {
                    b->next = g_pool;
                    g_pool = b;
                    ++g_pooled;
                }
        }
        if (CallBlock* b = g_pool) {
            g_pool = b->next;
            --g_pooled;
            *b = CallBlock{};
            b->capacity = kCallBlockBytes;
            return b;
        }
        bytes = kCallBlockBytes;
    }
    return heap_block(bytes);
}

void release_args(const CallBlock& b) noexcept {
    for (std::uint32_t i = 0; i < b.count; ++i) {
        const Value& v = b.args[i];
        if (v.element() != Type::Object || v.is_null()) continue;
        if (!v.is_array()) release(v.bits);
        else
            for (std::uint32_t k = 0; k < v.count; ++k) release(static_cast<const Handle*>(v.data)[k]);
    }
}

std::size_t align8(std::size_t n) noexcept { return (n + 7) & ~std::size_t{7}; }

// The element type of an array class's name ("[I", "[Ljava.lang.String;"); Object for other arrays, Void for no array.
Type array_element(std::string_view name) noexcept {
    if (name.size() < 2 || name[0] != '[') return Type::Void;
    switch (name[1]) {
        case 'Z': return Type::Boolean;
        case 'B': return Type::Byte;
        case 'C': return Type::Char;
        case 'S': return Type::Short;
        case 'I': return Type::Int;
        case 'J': return Type::Long;
        case 'F': return Type::Float;
        case 'D': return Type::Double;
        default: return name == "[Ljava.lang.String;" ? Type::String : Type::Object;
    }
}

// One argument as Java passed it, before it is copied.
struct Incoming {
    Ref local = nullptr;
    Type type = Type::Object;
    bool array = false;
    Slot scalar{};
    std::uint32_t count = 0;  // a string's code units, an array's elements
    std::uint32_t cls = 0;    // an object's class entry
};

// Copies an invocation out of Java: names, strings and arrays into one block, each object argument into a new handle.
Status record(Backend* b, std::uint64_t id, Ref method, Ref array, CallBlock*& out) {
    out = nullptr;
    const std::int32_t n = array == nullptr ? 0 : std::max(b->array_length(array), 0);
    if (n > static_cast<std::int32_t>(kMaxArguments)) return fail(Status::BadArgument, "a Java callback with more than 16 arguments");
    Incoming in[kMaxArguments];
    struct Locals {
        Backend* b;
        Incoming* in;
        std::int32_t n = 0;
        ~Locals() {
            for (std::int32_t i = 0; i < n; ++i) b->delete_local(in[i].local);
        }
    } locals{b, in};
    const std::int32_t method_length = method == nullptr ? 0 : std::max(b->string_length(method), 0);
    std::size_t bytes = align8(static_cast<std::size_t>(n) * sizeof(Value)) + align8(static_cast<std::size_t>(method_length) * sizeof(char16_t));
    const std::uint32_t string_class = well_known(b, g_string_class, "java.lang.String");
    for (std::int32_t i = 0; i < n; ++i) {
        Incoming& a = in[i];
        a.local = b->array_element(array, i);
        locals.n = i + 1;
        if (a.local == nullptr) continue;
        if ((a.type = b->unbox(a.local, a.scalar)) != Type::Void) continue;
        if (string_class != 0 && b->instance_of(a.local, class_at(string_class)->global)) {
            a.type = Type::String;
            a.count = static_cast<std::uint32_t>(std::max(b->string_length(a.local), 0));
            bytes += align8(a.count * sizeof(char16_t));
            continue;
        }
        a.type = Type::Object;
        if (Ref c = b->object_class(a.local)) {
            a.cls = class_of_ref(b, c);
            b->delete_local(c);
        }
        const Type element = a.cls != 0 ? array_element(class_at(a.cls)->name) : Type::Void;
        if (element == Type::Void) continue;
        a.array = true;
        a.type = element;
        a.count = static_cast<std::uint32_t>(std::max(b->array_length(a.local), 0));
        if (element == Type::Object) bytes += align8(a.count * sizeof(Handle));
        else if (element != Type::String) bytes += align8(a.count * element_size(element));
        else {
            bytes += align8(a.count * sizeof(Value));
            for (std::uint32_t k = 0; k < a.count; ++k)
                if (Ref e = b->array_element(a.local, static_cast<std::int32_t>(k))) {
                    bytes += align8(static_cast<std::size_t>(std::max(b->string_length(e), 0)) * sizeof(char16_t));
                    b->delete_local(e);
                }
        }
    }
    CallBlock* block = new_block(bytes);
    if (block == nullptr) return fail(Status::Full, "no memory for a Java callback's arguments");
    unsigned char* at = payload(block);
    auto* args = reinterpret_cast<Value*>(at);
    at += align8(static_cast<std::size_t>(n) * sizeof(Value));
    block->callback = id;
    block->args = args;
    block->method = reinterpret_cast<const char16_t*>(at);
    block->method_length = static_cast<std::uint32_t>(method_length);
    if (method_length > 0) b->string_region(method, method_length, reinterpret_cast<char16_t*>(at));
    at += align8(static_cast<std::size_t>(method_length) * sizeof(char16_t));
    Status status = Status::Ok;
    for (std::int32_t i = 0; i < n; ++i) {
        const Incoming& a = in[i];
        Value& v = args[i];
        block->count = static_cast<std::uint32_t>(i);
        if (a.local == nullptr) {
            v = Value::null(Type::Object);
        } else if (!a.array && a.type != Type::Object && a.type != Type::String) {
            Result r;
            (void)from_slot(b, Param{a.type}, a.scalar, Ask::Natural, r);
            v = r.value;
        } else if (!a.array && a.type == Type::String) {
            v = {static_cast<std::uint32_t>(Type::String) | Value::kUtf16, a.count, 0, at};
            if (a.count > 0) b->string_region(a.local, static_cast<std::int32_t>(a.count), reinterpret_cast<char16_t*>(at));
            at += align8(a.count * sizeof(char16_t));
        } else if (!a.array) {
            Handle h = 0;
            if ((status = allocate(b, b->new_global(a.local), a.cls, false, h)) != Status::Ok) break;
            v = Value::object(h);
        } else if (a.type == Type::Object) {
            auto* handles = reinterpret_cast<Handle*>(at);
            v = {static_cast<std::uint32_t>(Type::Object) | Value::kArray, 0, 0, handles};
            for (std::uint32_t k = 0; k < a.count && status == Status::Ok; ++k) {
                handles[k] = 0;
                if (Ref e = b->array_element(a.local, static_cast<std::int32_t>(k))) {
                    status = allocate(b, b->new_global(e), 0, false, handles[k]);
                    b->delete_local(e);
                }
                if (status == Status::Ok) v.count = k + 1;
            }
            at += align8(a.count * sizeof(Handle));
            if (status != Status::Ok) {
                block->count = static_cast<std::uint32_t>(i + 1);
                break;
            }
        } else if (a.type == Type::String) {
            auto* views = reinterpret_cast<Value*>(at);
            at += align8(a.count * sizeof(Value));
            for (std::uint32_t k = 0; k < a.count; ++k) {
                views[k] = Value::null(Type::String);
                if (Ref e = b->array_element(a.local, static_cast<std::int32_t>(k))) {
                    const std::int32_t length = std::max(b->string_length(e), 0);
                    views[k] = {static_cast<std::uint32_t>(Type::String) | Value::kUtf16, static_cast<std::uint32_t>(length), 0, at};
                    if (length > 0) b->string_region(e, length, reinterpret_cast<char16_t*>(at));
                    at += align8(static_cast<std::size_t>(length) * sizeof(char16_t));
                    b->delete_local(e);
                }
            }
            v = Value::strings({views, a.count});
        } else {
            v = {static_cast<std::uint32_t>(a.type) | Value::kArray, a.count, 0, at};
            if (a.count > 0) b->get_region(a.local, a.type, static_cast<std::int32_t>(a.count), at);
            at += align8(a.count * element_size(a.type));
        }
        block->count = static_cast<std::uint32_t>(i + 1);
    }
    if (status == Status::Ok && check_exception(b)) status = Status::Exception;
    if (status != Status::Ok) {
        release_args(*block);
        free_block(block);
        return status;
    }
    out = block;
    return Status::Ok;
}

// An Immediate handler's answer as a new local reference for Java; null for Void, null, or a failure (the thread's error says which).
Ref answer(Backend* b, const Value& v) {
    if (v.is_null() || v.element() == Type::Void) return nullptr;
    if (!v.is_array() && v.element() == Type::Object) {
        Pin pin;
        if (!pin.take(v.bits)) {
            (void)fail(Status::Released, "a Java callback answered a released handle");
            return nullptr;
        }
        return b->new_local(pin.ref());
    }
    Param p;
    p.type = v.element();
    p.array = v.is_array();
    CallFrame f;
    f.b = b;
    Slot slot{};
    if (to_slot(b, p, v, nullptr, f, slot) != Status::Ok) return nullptr;
    Ref out = nullptr;
    if (!p.array && p.type != Type::String) {
        out = b->box(p.type, slot);
    } else {
        out = slot.l;
        for (std::uint32_t i = 0; i < f.local_count; ++i)
            if (f.locals[i] == out) f.locals[i] = nullptr;
    }
    if (check_exception(b)) out = nullptr;
    return out;
}

std::mutex g_queue_mutex;
CallBlock* g_queue_head = nullptr;
CallBlock* g_queue_tail = nullptr;
std::atomic<std::uint32_t> g_queued{0};
std::atomic<core::Nanoseconds> g_full_warned{-1};

void drop_block(CallBlock* block) noexcept {
    release_args(*block);
    free_block(block);
    g_callback_drops.fetch_add(1, std::memory_order_relaxed);
}

void enqueue(CallBlock* block) noexcept {
    {
        std::lock_guard lock(g_queue_mutex);
        if (g_queued.load(std::memory_order_relaxed) < kMaxQueuedCalls) {
            if (g_queue_tail != nullptr) g_queue_tail->next = block;
            else g_queue_head = block;
            g_queue_tail = block;
            g_queued.fetch_add(1, std::memory_order_release);
            return;
        }
    }
    drop_block(block);
    const core::Nanoseconds now = core::now();
    core::Nanoseconds last = g_full_warned.load(std::memory_order_relaxed);
    if ((last < 0 || now - last >= 1'000'000'000) && g_full_warned.compare_exchange_strong(last, now, std::memory_order_relaxed))
        core::emit(core::Severity::Warning, "platform",
                   "java: " + std::to_string(kMaxQueuedCalls) + " Frame callbacks wait for poll_events; the newest are dropped");
}

void run(const Entered& e, const Invocation& call, Value& result) {
    const Running mark{call.callback, t_running};
    t_running = &mark;
    e.fn(call, result, e.user);
    t_running = mark.outer;
    g_callback_calls.fetch_add(1, std::memory_order_relaxed);
}

void reset_callbacks() noexcept {
    CallBlock* list = nullptr;
    {
        std::lock_guard lock(g_queue_mutex);
        list = g_queue_head;
        g_queue_head = g_queue_tail = nullptr;
        g_queued.store(0);
    }
    while (list != nullptr) {
        CallBlock* next = list->next;
        free_block(list);  // its handles go with reset_handles
        list = next;
    }
    std::lock_guard lock(g_callback_mutex);
    g_free_callbacks.clear();
    for (std::uint32_t i = g_next_callback; i-- > 0;) {
        CallbackSlot& s = *callback_at(i);
        if (s.state != kFree) {
            s.generation = s.generation + 1 == 0 ? 1 : s.generation + 1;
            s.state = kFree;
            s.fn = nullptr;
            s.user = nullptr;
            ++s.frees;
        }
        g_free_callbacks.push_back(i);
    }
    g_callbacks.store(0);
    g_callback_calls.store(0);
    g_callback_drops.store(0);
    g_callback_done.notify_all();
}

}  // namespace

namespace detail {

void set_backend(Backend* backend) noexcept {
    Backend* old = g_backend.exchange(nullptr, std::memory_order_acq_rel);
    if (old != nullptr && old != backend && old->attach()) {
        reset_handles(old);
        reset_classes(old);
    } else {
        reset_handles(nullptr);
        reset_classes(nullptr);
    }
    reset_callbacks();
    reset_members();
    g_calls.store(0);
    g_exceptions.store(0);
    g_resolutions.store(0);
    g_java_ns.store(0);
    g_epoch.fetch_add(1, std::memory_order_acq_rel);
    g_backend.store(backend, std::memory_order_release);
}

Backend* backend() noexcept { return g_backend.load(std::memory_order_acquire); }

}  // namespace detail

const Error& last_error() noexcept { return thread_state().error; }

bool available() noexcept {
    Backend* b = g_backend.load(std::memory_order_acquire);
    return b != nullptr && b->available();
}

Status find_class(std::string_view name, Handle& out) noexcept {
    out = 0;
    Backend* b = ready();
    if (b == nullptr) return not_available();
    std::string binary(name);
    std::replace(binary.begin(), binary.end(), '/', '.');
    if (!valid_class_name(binary)) return fail(Status::BadArgument, "malformed class name " + std::string(name));
    Status s = Status::Ok;
    const std::uint32_t index = class_named(b, binary, s);
    if (index == 0) return s;
    detail::Ref global = b->new_global(class_at(index)->global);
    return allocate(b, global, index, true, out);
}

Status activity(Handle& out) noexcept {
    out = 0;
    Backend* b = ready();
    if (b == nullptr) return not_available();
    detail::Ref local = b->activity();
    if (local == nullptr) return fail(Status::NotAvailable, "no activity");
    std::uint32_t cls = g_activity_class.load(std::memory_order_acquire);
    if (cls == 0) {
        if (detail::Ref c = b->object_class(local); c != nullptr) {
            cls = class_of_ref(b, c);
            b->delete_local(c);
            g_activity_class.store(cls, std::memory_order_release);
        }
    }
    detail::Ref global = b->new_global(local);
    b->delete_local(local);
    return allocate(b, global, cls, false, out);
}

Status class_of(Handle object, Handle& out) noexcept {
    out = 0;
    Backend* b = ready();
    if (b == nullptr) return not_available();
    Pin pin;
    if (!pin.take(object)) return fail(Status::Released, "a released or unknown handle");
    const std::uint32_t index = runtime_class(b, pin);
    if (index == 0) return fail(Status::Released, "the handle's class is not known");
    return allocate(b, b->new_global(class_at(index)->global), index, true, out);
}

Status find_member(Handle cls, MemberKind kind, std::string_view name, std::string_view descriptor, Member& out) noexcept {
    out = 0;
    Backend* b = ready();
    if (b == nullptr) return not_available();
    if (kind != MemberKind::Constructor && !member_name(name)) return fail(Status::BadArgument, "a member name is printable ASCII without ;()[/. : " + std::string(name));
    Pin pin;
    Status s = Status::Ok;
    const std::uint32_t index = class_of_handle(b, cls, pin, s);
    if (index == 0) return s;
    return member_by_descriptor(b, index, kind, kind == MemberKind::Constructor ? std::string_view() : name, descriptor, out);
}

Status resolve_member(Handle cls, MemberKind kind, std::string_view name, std::span<const Value> args, Type result, bool result_array, Member& out) noexcept {
    out = 0;
    Backend* b = ready();
    if (b == nullptr) return not_available();
    if (kind != MemberKind::Constructor && !member_name(name)) return fail(Status::BadArgument, "a member name is printable ASCII without ;()[/. : " + std::string(name));
    Pin pin;
    Status s = Status::Ok;
    const std::uint32_t index = class_of_handle(b, cls, pin, s);
    if (index == 0) return s;
    ArgKey keys[kMaxArguments];
    if (const Status k = arg_keys(b, args, keys); k != Status::Ok) return k;
    std::vector<char16_t>& wide = thread_state().text;
    wide.clear();
    if (!widen(name, wide)) return fail(Status::BadArgument, "a member name is not valid UTF-8");
    const std::u16string_view name16(wide.data(), wide.size());
    return resolve(b, index, kind, name16, args, {keys, args.size()}, static_cast<std::uint32_t>(result) | (result_array ? Value::kArray : 0u), out);
}

Status call(Member method, Handle target, std::span<const Value> args, Result& out) noexcept { return call_impl(method, target, args, out, Ask::Natural); }
Status get(Member field, Handle target, Result& out) noexcept { return field_impl(field, target, nullptr, &out, Ask::Natural); }
Status set(Member field, Handle target, const Value& value) noexcept { return field_impl(field, target, &value, nullptr, Ask::Natural); }

Status retain(Handle h, Handle& out) noexcept {
    out = 0;
    Backend* b = ready();
    if (b == nullptr) return not_available();
    Pin pin;
    if (!pin.take(h)) return fail(Status::Released, "a released or unknown handle");
    const bool cls = pin.is_class();
    return allocate(b, b->new_global(pin.ref()), cls ? class_handle_index(b, pin) : object_class_index(pin), cls, out);
}

void release(Handle h) noexcept {
    const auto index = static_cast<std::uint32_t>(h & 0xFFFFFFFFu);
    if (index == 0) return;
    HandleSlot* s = slot_at(index - 1);
    if (s == nullptr) return;
    const auto generation = static_cast<std::uint32_t>(h >> 32);
    std::uint32_t state = s->state.load(std::memory_order_seq_cst);
    for (;;) {
        if (s->generation.load(std::memory_order_seq_cst) != generation || (state & kStateMask) != kLive) return;
        if (s->state.compare_exchange_weak(state, kDead | (state & kClassBit), std::memory_order_seq_cst)) break;  // a pinned class stays a class
    }
    if (s->users.load(std::memory_order_seq_cst) == 0) finalize(*s, index - 1);
}

bool same_object(Handle a, Handle c) noexcept {
    Backend* b = ready();
    if (b == nullptr) return false;
    Pin x, y;
    const bool ax = a != 0 && x.take(a), cy = c != 0 && y.take(c);
    if (a == 0 || c == 0) return a == c || (a == 0 ? !cy && c == 0 : false);
    return ax && cy && b->same(x.ref(), y.ref());
}

bool instance_of(Handle object, Handle cls) noexcept {
    Backend* b = ready();
    if (b == nullptr) return false;
    Pin o, c;
    if (!o.take(object) || !c.take(cls) || !c.is_class()) return false;
    return b->instance_of(o.ref(), c.ref());
}

Status make_callback(CallbackFn fn, void* user, Delivery delivery, std::uint64_t& id) noexcept {
    id = 0;
    if (fn == nullptr || static_cast<std::uint8_t>(delivery) > static_cast<std::uint8_t>(Delivery::Immediate))
        return fail(Status::BadArgument, "a callback needs a function and a delivery");
    Backend* b = g_backend.load(std::memory_order_acquire);
    if (b == nullptr) return not_available();
    if (!b->callbacks_registered()) return fail(Status::NotAvailable, "the shell's JageCallback is not registered");
    std::lock_guard lock(g_callback_mutex);
    std::uint32_t index = 0;
    if (!g_free_callbacks.empty()) {
        index = g_free_callbacks.back();
        g_free_callbacks.pop_back();
    } else if (g_next_callback < kMaxCallbacks) {
        index = g_next_callback++;
        if (!g_callback_blocks[index / kCallbackBlock]) g_callback_blocks[index / kCallbackBlock] = std::make_unique<CallbackSlot[]>(kCallbackBlock);
    } else {
        return fail(Status::Full, std::to_string(kMaxCallbacks) + " Java callbacks are alive");
    }
    CallbackSlot& s = *callback_at(index);
    s.fn = fn;
    s.user = user;
    s.delivery = delivery;
    s.running = 0;
    s.state = kLive;
    g_callbacks.fetch_add(1, std::memory_order_relaxed);
    id = (static_cast<std::uint64_t>(s.generation) << 32) | (index + 1);
    return Status::Ok;
}

void drop_callback(std::uint64_t id) noexcept {
    std::unique_lock lock(g_callback_mutex);
    std::uint32_t index = 0;
    CallbackSlot* s = live_callback(id, index);
    if (s == nullptr) return;
    s->state = kDead;
    s->generation = s->generation + 1 == 0 ? 1 : s->generation + 1;
    g_callbacks.fetch_sub(1, std::memory_order_relaxed);
    if (s->running == 0) {
        free_callback_locked(*s, index);
        return;
    }
    if (inside(id)) return;  // the run that called this frees the slot when it ends
    const std::uint32_t frees = s->frees;
    g_callback_done.wait(lock, [&] { return s->frees != frees; });
}

Status implement(std::uint64_t callback, std::span<const std::string_view> interfaces, Handle& out) noexcept {
    out = 0;
    Backend* b = ready();
    if (b == nullptr) return not_available();
    if (!b->callbacks_registered()) return fail(Status::NotAvailable, "the shell's JageCallback is not registered");
    if (interfaces.empty() || interfaces.size() > kMaxArguments) return fail(Status::BadArgument, "implement takes 1 to 16 interfaces");
    {
        std::lock_guard lock(g_callback_mutex);
        std::uint32_t index = 0;
        if (live_callback(callback, index) == nullptr) return fail(Status::Released, "a dropped or unknown callback");
    }
    detail::Ref classes[kMaxArguments] = {};
    for (std::size_t i = 0; i < interfaces.size(); ++i) {
        std::string binary(interfaces[i]);
        std::replace(binary.begin(), binary.end(), '/', '.');
        if (!valid_class_name(binary)) return fail(Status::BadArgument, "malformed interface name " + binary);
        Status s = Status::Ok;
        const std::uint32_t index = class_named(b, binary, s);
        if (index == 0) return s;
        classes[i] = class_at(index)->global;
    }
    detail::Ref proxy = b->proxy(callback, classes, static_cast<std::uint32_t>(interfaces.size()));
    if (proxy == nullptr) return check_exception(b) ? Status::Exception : fail(Status::Exception, "Java made no proxy of the interfaces");
    const Status s = allocate(b, b->new_global(proxy), 0, false, out);
    b->delete_local(proxy);
    return s;
}

std::size_t deliver_callbacks() noexcept {
    if (g_queued.load(std::memory_order_acquire) == 0) return 0;
    CallBlock* list = nullptr;
    {
        std::lock_guard lock(g_queue_mutex);
        list = g_queue_head;
        g_queue_head = g_queue_tail = nullptr;
        g_queued.store(0, std::memory_order_relaxed);
    }
    std::size_t ran = 0;
    while (list != nullptr) {
        CallBlock* block = list;
        list = list->next;
        Entered e;
        if (!enter(block->callback, e)) {
            drop_block(block);
            continue;
        }
        Value ignored{};
        run(e, {block->callback, {block->method, block->method_length}, {block->args, block->count}}, ignored);
        leave(e.index);
        release_args(*block);
        free_block(block);
        ++ran;
    }
    return ran;
}

namespace detail {

Ref dispatch_callback(std::uint64_t callback, Ref method, Ref args) noexcept {
    Backend* b = ready();
    Entered e;
    if (b == nullptr || !enter(callback, e)) {
        g_callback_drops.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    CallBlock* block = nullptr;
    if (const Status s = record(b, callback, method, args, block); s != Status::Ok) {
        leave(e.index);
        g_callback_drops.fetch_add(1, std::memory_order_relaxed);
        core::emit(core::Severity::Warning, "platform", "java: a callback's arguments were not taken (" + std::string(status_name(s)) + "): " + last_error().message);
        return nullptr;
    }
    if (e.delivery == Delivery::Frame) {
        leave(e.index);
        enqueue(block);
        return nullptr;
    }
    Value result{};
    run(e, {callback, {block->method, block->method_length}, {block->args, block->count}}, result);
    Ref out = answer(b, result);
    leave(e.index);
    release_args(*block);
    free_block(block);
    return out;
}

}  // namespace detail

Stats stats() noexcept {
    Stats s;
    s.live = g_live.load(std::memory_order_relaxed);
    s.peak = g_peak.load(std::memory_order_relaxed);
    Backend* b = g_backend.load(std::memory_order_acquire);
    s.attached_threads = b != nullptr ? b->attached_threads() : 0;
    s.members = g_member_count.load(std::memory_order_relaxed);
    s.callbacks = g_callbacks.load(std::memory_order_relaxed);
    s.callback_calls = g_callback_calls.load(std::memory_order_relaxed);
    s.callback_drops = g_callback_drops.load(std::memory_order_relaxed);
    s.calls = g_calls.load(std::memory_order_relaxed);
    s.exceptions = g_exceptions.load(std::memory_order_relaxed);
    s.resolutions = g_resolutions.load(std::memory_order_relaxed);
    s.scratch_bytes = g_scratch.load(std::memory_order_relaxed);
    s.java_ns = g_java_ns.load(std::memory_order_relaxed);
    return s;
}

namespace detail {

// The ABI's named path: resolves against the target (the object, or the class for a static member and a constructor) and calls,
// reads or writes in one step; `result` the asked type with kArray, Void for any.
Status call_named(Handle target, MemberKind kind, std::u16string_view name, std::span<const Value> args, std::uint32_t result, Result* out) noexcept {
    Result sink;
    Result& o = out != nullptr ? *out : sink;
    o.value = Value{};
    Backend* b = ready();
    if (b == nullptr) return not_available();
    if (args.size() > kMaxArguments) return fail(Status::BadArgument, "more than 16 arguments");
    if (kind != MemberKind::Constructor && !member_name(name)) return fail(Status::BadArgument, "a member name is printable ASCII without ;()[/. ");
    std::uint32_t cls = 0;
    if (const Status s = named_class(b, target, kind, cls); s != Status::Ok) return s;
    ArgKey keys[kMaxArguments];
    const bool field = is_field(kind);
    const std::span<const Value> fit_args = field ? std::span<const Value>() : args;
    if (const Status s = arg_keys(b, fit_args, keys); s != Status::Ok) return s;
    Member m = 0;
    const std::uint32_t asked = field && !args.empty() ? 0u : result;
    if (const Status s = resolve(b, cls, kind, name, fit_args, {keys, fit_args.size()}, asked, m); s != Status::Ok) return s;
    const bool scalar = (result & Value::kArray) == 0;
    const std::uint32_t asked_type = result & Value::kTypeMask;
    const Ask ask = out == nullptr ? Ask::Discard
                    : !scalar ? Ask::Natural
                    : asked_type == static_cast<std::uint32_t>(Type::Object) ? Ask::Object
                    : asked_type == static_cast<std::uint32_t>(Type::String) ? Ask::String : Ask::Natural;
    if (field) {
        if (!args.empty()) return field_impl(m, is_static(kind) ? 0 : target, &args[0], nullptr, Ask::Natural);
        return field_impl(m, is_static(kind) ? 0 : target, nullptr, &o, ask);
    }
    return call_impl(m, kind == MemberKind::Method ? target : 0, args, o, ask);
}

Status call_member(Member method, Handle target, std::span<const Value> args, Result* out) noexcept {
    Result sink;
    return call_impl(method, target, args, out != nullptr ? *out : sink, out != nullptr ? Ask::Natural : Ask::Discard);
}

double reference_call_ns(Handle receiver, std::uint32_t calls) noexcept {
    Backend* b = ready();
    if (b == nullptr) {
        (void)not_available();
        return -1;
    }
    Pin pin;
    if (receiver != 0 && (!pin.take(receiver) || pin.is_class())) {
        (void)fail(Status::BadArgument, "the receiver of the cost reference is no object handle");
        return -1;
    }
    return b->reference_ns(receiver != 0 ? pin.ref() : nullptr, calls);
}

bool cost_parts_ns(Member method, Handle target, std::span<const Value> args, std::uint32_t calls, double (&out)[4]) noexcept {
    for (double& o : out) o = -1;
    Result r;
    if (calls == 0 || call_impl(method, target, args, r, Ask::Discard) != Status::Ok) return false;
    // each cut: 0 the attach check, 1 the pin, 2 the arguments, 3 the JNI call
    const auto cut = [&](int last) {
        CallParts c;
        c.b = ready();
        if (c.b == nullptr || last == 0) return;
        if (pin_part(c, method, target, args) != Status::Ok || last == 1) return;
        if (arguments_part(c, args) != Status::Ok || last == 2) return;
        Slot result;
        if (invoke_part(c, result) == Status::Ok && object_result(*c.r)) c.b->delete_local(result.l);
    };
    for (int last = 0; last < 4; ++last) {
        for (std::uint32_t i = 0; i < 1000; ++i) cut(last);
        const core::Nanoseconds start = core::now();
        for (std::uint32_t i = 0; i < calls; ++i) cut(last);
        out[last] = static_cast<double>(core::now() - start) / calls;
    }
    // a measurement, not calls of the game: Stats::calls leaves the cut calls and the check call out
    g_calls.fetch_sub(3 * (static_cast<std::uint64_t>(calls) + 1000) + 1, std::memory_order_relaxed);
    return true;
}

std::u16string_view error_text(std::uint32_t which) noexcept {
    thread_local std::u16string text;
    text.clear();
    const Error& e = thread_state().error;
    std::vector<char16_t> wide;
    (void)widen(which == 2 ? std::string_view(e.exception_class) : std::string_view(e.message), wide);
    text.assign(wide.begin(), wide.end());
    return text;
}


}  // namespace detail

}  // namespace jage::platform::java
