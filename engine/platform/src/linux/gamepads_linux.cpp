// Native Linux evdev gamepad backend: /dev/input discovery, inotify hot-plug, EVIOCGRAB dedup, and FF_RUMBLE.
#include "linux_gamepads_internal.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <linux/input.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <span>
#include <string_view>
#include <utility>

#include "../posix/interrupted.hpp"
#include "linux_gamepad_translate.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/time.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {

using namespace linux_evdev;

static_assert(kEvSyn == EV_SYN && kEvKey == EV_KEY && kEvAbs == EV_ABS && kEvFf == EV_FF);
static_assert(kSynReport == SYN_REPORT && kSynDropped == SYN_DROPPED);
static_assert(kBtnTrigger == BTN_TRIGGER && kBtnThumb == BTN_THUMB && kBtnThumb2 == BTN_THUMB2 && kBtnTop == BTN_TOP);
static_assert(kBtnTop2 == BTN_TOP2 && kBtnPinkie == BTN_PINKIE && kBtnBase == BTN_BASE && kBtnBase2 == BTN_BASE2);
static_assert(kBtnBase3 == BTN_BASE3 && kBtnBase4 == BTN_BASE4 && kBtnBase5 == BTN_BASE5 && kBtnBase6 == BTN_BASE6);
static_assert(kBtnSouth == BTN_SOUTH && kBtnEast == BTN_EAST && kBtnNorth == BTN_NORTH && kBtnWest == BTN_WEST);
static_assert(kBtnTl == BTN_TL && kBtnTr == BTN_TR && kBtnTl2 == BTN_TL2 && kBtnTr2 == BTN_TR2);
static_assert(kBtnSelect == BTN_SELECT && kBtnStart == BTN_START && kBtnMode == BTN_MODE);
static_assert(kBtnThumbL == BTN_THUMBL && kBtnThumbR == BTN_THUMBR);
static_assert(kBtnDpadUp == BTN_DPAD_UP && kBtnDpadDown == BTN_DPAD_DOWN && kBtnDpadLeft == BTN_DPAD_LEFT && kBtnDpadRight == BTN_DPAD_RIGHT);
static_assert(kAbsX == ABS_X && kAbsY == ABS_Y && kAbsZ == ABS_Z && kAbsRx == ABS_RX && kAbsRy == ABS_RY && kAbsRz == ABS_RZ);
static_assert(kAbsHat0X == ABS_HAT0X && kAbsHat0Y == ABS_HAT0Y && kAbsHat2X == ABS_HAT2X && kAbsHat2Y == ABS_HAT2Y);
static_assert(kBtnMisc == BTN_MISC && kBtnJoystick == BTN_JOYSTICK && kKeyMax == KEY_MAX && kAbsHat3Y == ABS_HAT3Y && kAbsMax == ABS_MAX);

constexpr std::size_t kMaxTrackedNodes = kMaxGamepads * 2u + 1u;
constexpr std::size_t kMaxEventsPerSlotPerPoll = 512u;
constexpr std::size_t kMaxResyncDrainEvents = 4096u;
constexpr std::int64_t kRumbleRefreshNs = 3'000'000'000LL;

constexpr std::uint16_t kLetterKeys[26] = {
    KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J, KEY_K, KEY_L, KEY_M,
    KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T, KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
};

constexpr std::uint16_t kResyncKeyCodes[29] = {
    kBtnTrigger, kBtnThumb, kBtnThumb2, kBtnTop, kBtnTop2, kBtnPinkie,
    kBtnBase, kBtnBase2, kBtnBase3, kBtnBase4, kBtnBase5, kBtnBase6,
    kBtnSouth, kBtnEast, kBtnNorth, kBtnWest, kBtnTl, kBtnTr, kBtnTl2, kBtnTr2,
    kBtnSelect, kBtnStart, kBtnMode, kBtnThumbL, kBtnThumbR,
    kBtnDpadUp, kBtnDpadDown, kBtnDpadLeft, kBtnDpadRight,
};

constexpr std::uint16_t kResyncAbsCodes[10] = {
    kAbsX, kAbsY, kAbsZ, kAbsRx, kAbsRy, kAbsRz, kAbsHat0X, kAbsHat0Y, kAbsHat2X, kAbsHat2Y,
};

template <std::size_t N>
bool bit_is_set(const unsigned char (&bits)[N], std::size_t bit) noexcept {
    return (bit / 8u) < N && ((bits[bit / 8u] & static_cast<unsigned char>(1u << (bit % 8u))) != 0u);
}

template <typename Arg>
int ioctl_retry_eintr(int fd, unsigned long req, Arg arg) noexcept {
    int rc = -1;
    do {
        rc = ::ioctl(fd, req, arg);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

int (*g_upload)(int fd, void* effect) noexcept = nullptr;

int upload_effect(int fd, struct ff_effect* effect) noexcept {
    return g_upload != nullptr ? g_upload(fd, effect) : ioctl_retry_eintr(fd, EVIOCSFF, effect);
}

bool probe_grabbed(int fd) noexcept {
    if (fd < 0) return false;
    if (ioctl_retry_eintr(fd, EVIOCGRAB, std::intptr_t{1}) == 0) {
        (void)ioctl_retry_eintr(fd, EVIOCGRAB, std::intptr_t{0});
        return false;
    }
    return errno == EBUSY;
}

bool write_input_event(int fd, const struct input_event& ev) noexcept {
    const auto* ptr = reinterpret_cast<const unsigned char*>(&ev);
    std::size_t written = 0;
    while (written < sizeof(ev)) {
        const ssize_t n = ::write(fd, ptr + written, sizeof(ev) - written);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        written += static_cast<std::size_t>(n);
    }
    return true;
}

template <std::size_t N>
AbsRange query_abs_range(int fd, const unsigned char (&abs_bits)[N], std::uint16_t code) noexcept {
    if (!bit_is_set(abs_bits, code)) return {};
    struct input_absinfo info{};
    if (ioctl_retry_eintr(fd, EVIOCGABS(static_cast<unsigned int>(code)), &info) < 0) return {};
    return AbsRange{info.minimum, info.maximum, info.value, true, info.fuzz != 0 || info.flat != 0 || info.resolution != 0};
}

struct NodeEntry {
    bool used = false;
    std::uint32_t node_id = 0;
    int fd = -1;
    bool writable = false;
    bool has_rumble = false;
    std::int16_t ff_effect_id = -1;
    bool ff_playing = false;
    std::uint16_t last_strong = 0;
    std::uint16_t last_weak = 0;
    std::int64_t ff_refresh_ns = 0;
    bool rumble_error_logged = false;
};

struct PendingDiag {
    core::Severity severity = core::Severity::Info;
    char message[160] = {};
};

struct PendingBatch {
    EvdevPollBatch poll;
    PendingDiag diags[16];
    std::size_t diag_count = 0;

    void push_diag(core::Severity sev, const char* msg) noexcept {
        if (diag_count >= std::size(diags) || msg == nullptr) return;
        PendingDiag& d = diags[diag_count++];
        d.severity = sev;
        std::snprintf(d.message, sizeof(d.message), "%s", msg);
    }
};

void flush_batch(const PendingBatch& batch) {
    batch.poll.flush();
    for (std::size_t i = 0; i < batch.diag_count; ++i) core::emit(batch.diags[i].severity, "platform", batch.diags[i].message);
}

struct LinuxGamepadState {
    std::mutex mutex;
    bool initialized = false;
    int inotify_fd = -1;
    int inotify_wd = -1;
    EvdevSession session;
    NodeEntry nodes[kMaxTrackedNodes];
    std::atomic<bool> any_rumble_capable{false};
    std::uint64_t mapping_generation = 0;
};

LinuxGamepadState& state() {
    static LinuxGamepadState s;
    return s;
}

NodeEntry* find_node_locked(LinuxGamepadState& s, std::uint32_t node_id) noexcept {
    for (NodeEntry& n : s.nodes)
        if (n.used && n.node_id == node_id) return &n;
    return nullptr;
}

NodeEntry* alloc_node_locked(LinuxGamepadState& s) noexcept {
    for (NodeEntry& n : s.nodes)
        if (!n.used) return &n;
    return nullptr;
}

void stop_rumble_fd_locked(NodeEntry& node) noexcept {
    if (node.fd < 0 || node.ff_effect_id < 0 || !node.ff_playing) return;
    struct input_event ev{};
    ev.type = EV_FF;
    ev.code = static_cast<std::uint16_t>(node.ff_effect_id);
    ev.value = 0;
    (void)write_input_event(node.fd, ev);
    node.ff_playing = false;
    node.last_strong = 0;
    node.last_weak = 0;
}

void close_node_locked(NodeEntry& node) noexcept {
    if (node.fd >= 0) {
        stop_rumble_fd_locked(node);
        if (node.ff_effect_id >= 0) {
            (void)ioctl_retry_eintr(node.fd, EVIOCRMFF, static_cast<int>(node.ff_effect_id));
        }
        (void)::close(node.fd);
    }
    node = NodeEntry{};
}

void refresh_rumble_capability_locked(LinuxGamepadState& s) noexcept {
    bool any = false;
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!s.session.active[i].occupied) continue;
        const NodeEntry* node = find_node_locked(s, s.session.active[i].node_id);
        if (node != nullptr && node->fd >= 0 && node->writable && node->has_rumble) {
            any = true;
            break;
        }
    }
    s.any_rumble_capable.store(any, std::memory_order_release);
}

struct SinkContext {
    LinuxGamepadState* state = nullptr;
    PendingBatch* batch = nullptr;
};

EvdevSession::Sink make_sink(SinkContext& ctx) noexcept {
    EvdevSession::Sink sink;
    sink.user = &ctx;
    sink.on_connect = [](std::uint32_t slot, const GamepadInfo& info, void* user) noexcept {
        static_cast<SinkContext*>(user)->batch->poll.on_connect(slot, info);
    };
    sink.on_state = [](std::uint32_t slot, const GamepadState& st, void* user) noexcept {
        static_cast<SinkContext*>(user)->batch->poll.on_state(slot, st);
    };
    sink.on_disconnect = [](std::uint32_t slot, void* user) noexcept {
        static_cast<SinkContext*>(user)->batch->poll.on_disconnect(slot);
    };
    sink.is_grabbed = [](std::uint32_t node_id, void* user) noexcept {
        auto* c = static_cast<SinkContext*>(user);
        const NodeEntry* node = find_node_locked(*c->state, node_id);
        return node == nullptr || node->fd < 0 || probe_grabbed(node->fd);
    };
    return sink;
}

void resync_slot_locked(LinuxGamepadState& s, std::uint32_t slot, const EvdevSession::Sink& sink) noexcept {
    if (slot >= kMaxGamepads || !s.session.active[slot].occupied) return;
    const std::uint32_t node_id = s.session.active[slot].node_id;
    const NodeEntry* node = find_node_locked(s, node_id);
    if (node == nullptr || node->fd < 0) return;

    // Drain queued events first so stale EV_ABS from standby or SYN_DROPPED cannot clobber resynced axes.
    struct input_event drain_buf[64];
    std::size_t drained = 0;
    while (drained < kMaxResyncDrainEvents) {
        const ssize_t n = ::read(node->fd, drain_buf, sizeof(drain_buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        const std::size_t count = static_cast<std::size_t>(n) / sizeof(struct input_event);
        if (count == 0) break;
        drained += count;
        if (count < std::size(drain_buf)) break;
    }

    // a pad read through a mapping row is asked for its own raw codes too
    const PadTranslator& translator = s.session.active[slot].translator;
    const std::size_t raw_buttons = translator.mapped ? translator.desc.raw_button_count : 0u;
    const std::size_t raw_axes = translator.mapped ? translator.desc.raw_axis_count : 0u;

    unsigned char key_bits[(KEY_MAX + 7u) / 8u + 1u] = {};
    std::pair<std::uint16_t, bool> keys[std::size(kResyncKeyCodes) + controller_map::kMaxRawButtons];
    std::size_t key_count = 0;
    if (ioctl_retry_eintr(node->fd, EVIOCGKEY(sizeof(key_bits)), key_bits) >= 0) {
        for (const std::uint16_t code : kResyncKeyCodes) {
            keys[key_count++] = {code, bit_is_set(key_bits, code)};
        }
        for (std::size_t i = 0; i < raw_buttons; ++i) {
            keys[key_count++] = {translator.desc.raw_buttons[i], bit_is_set(key_bits, translator.desc.raw_buttons[i])};
        }
    }

    std::pair<std::uint16_t, std::int32_t> abs_vals[std::size(kResyncAbsCodes) + controller_map::kMaxRawAxes];
    std::size_t abs_count = 0;
    const auto read_abs = [&](std::uint16_t code) {
        struct input_absinfo info{};
        if (ioctl_retry_eintr(node->fd, EVIOCGABS(static_cast<unsigned int>(code)), &info) >= 0) {
            abs_vals[abs_count++] = {code, info.value};
        }
    };
    for (const std::uint16_t code : kResyncAbsCodes) read_abs(code);
    for (std::size_t i = 0; i < raw_axes; ++i) read_abs(translator.desc.raw_axes[i]);
    (void)s.session.apply_resync(node_id, std::span<const std::pair<std::uint16_t, bool>>(keys, key_count),
                                 std::span<const std::pair<std::uint16_t, std::int32_t>>(abs_vals, abs_count), sink);
}

void flush_pending_resyncs_locked(LinuxGamepadState& s, PendingBatch& batch, const EvdevSession::Sink& sink) noexcept {
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (!batch.poll.needs_resync[i]) continue;
        batch.poll.needs_resync[i] = false;
        resync_slot_locked(s, i, sink);
    }
}

enum class OpenResult { Skipped, Opened, Denied, Failed };

OpenResult probe_node_locked(LinuxGamepadState& s, std::uint32_t node_id, PendingBatch& batch) noexcept {
    if (s.session.tracks_node(node_id)) return OpenResult::Skipped;

    char path[32];
    std::snprintf(path, sizeof(path), "/dev/input/event%u", node_id);
    bool writable = true;
    int fd = ::open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 && (errno == EACCES || errno == EPERM || errno == EROFS)) {
        writable = false;
        fd = ::open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    }
    if (fd < 0) return (errno == EACCES || errno == EPERM) ? OpenResult::Denied : OpenResult::Failed;

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode)) {
        (void)::close(fd);
        return OpenResult::Opened;
    }

    DeviceDescriptor desc;
    struct input_id id{};
    if (ioctl_retry_eintr(fd, EVIOCGID, &id) == 0) {
        desc.bus = id.bustype;
        desc.vendor = id.vendor;
        desc.product = id.product;
        desc.version = id.version;
    }
    char raw_name[128] = {};
    if (ioctl_retry_eintr(fd, EVIOCGNAME(sizeof(raw_name)), raw_name) >= 0) {
        raw_name[sizeof(raw_name) - 1u] = '\0';
        set_name(desc, std::string_view(raw_name));
    }

    unsigned char ev_bits[(EV_MAX + 7u) / 8u + 1u] = {};
    unsigned char key_bits[(KEY_MAX + 7u) / 8u + 1u] = {};
    unsigned char abs_bits[(ABS_MAX + 7u) / 8u + 1u] = {};
    unsigned char ff_bits[(FF_MAX + 7u) / 8u + 1u] = {};
    unsigned char prop_bits[(INPUT_PROP_MAX + 7u) / 8u + 1u] = {};

    if (ioctl_retry_eintr(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) >= 0) {
        desc.has_ev_key = bit_is_set(ev_bits, EV_KEY);
        desc.has_ev_abs = bit_is_set(ev_bits, EV_ABS);
        desc.has_ev_ff = bit_is_set(ev_bits, EV_FF);
    }
    if (desc.has_ev_key && ioctl_retry_eintr(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) >= 0) {
        desc.has_btn_south = bit_is_set(key_bits, BTN_SOUTH);
        desc.has_joystick_buttons = bit_is_set(key_bits, BTN_TRIGGER) || bit_is_set(key_bits, BTN_THUMB);
        desc.has_btn_tl2 = bit_is_set(key_bits, BTN_TL2);
        desc.has_btn_tr2 = bit_is_set(key_bits, BTN_TR2);
        for (const std::uint16_t k : kLetterKeys) {
            if (bit_is_set(key_bits, k)) { desc.has_keyboard_letters = true; break; }
        }
        if (bit_is_set(key_bits, BTN_TOOL_FINGER)) desc.has_touch_mt = true;
        collect_raw_buttons(desc, [](std::uint16_t code, void* user) { return bit_is_set(*static_cast<decltype(key_bits)*>(user), code); }, &key_bits);
    }
    if (desc.has_ev_abs && ioctl_retry_eintr(fd, EVIOCGBIT(EV_ABS, sizeof(abs_bits)), abs_bits) >= 0) {
        if (bit_is_set(abs_bits, ABS_MT_POSITION_X)) desc.has_touch_mt = true;
        desc.abs_x = query_abs_range(fd, abs_bits, kAbsX);
        desc.abs_y = query_abs_range(fd, abs_bits, kAbsY);
        desc.abs_z = query_abs_range(fd, abs_bits, kAbsZ);
        desc.abs_rx = query_abs_range(fd, abs_bits, kAbsRx);
        desc.abs_ry = query_abs_range(fd, abs_bits, kAbsRy);
        desc.abs_rz = query_abs_range(fd, abs_bits, kAbsRz);
        desc.abs_hat0x = query_abs_range(fd, abs_bits, kAbsHat0X);
        desc.abs_hat0y = query_abs_range(fd, abs_bits, kAbsHat0Y);
        desc.abs_hat2x = query_abs_range(fd, abs_bits, kAbsHat2X);
        desc.abs_hat2y = query_abs_range(fd, abs_bits, kAbsHat2Y);
        bool digital_hat[4] = {};
        for (std::uint16_t pair = 0; pair < 4; ++pair) {
            const std::uint16_t x = static_cast<std::uint16_t>(kAbsHat0X + 2 * pair);
            digital_hat[pair] = add_raw_hat(desc, x, query_abs_range(fd, abs_bits, x), query_abs_range(fd, abs_bits, static_cast<std::uint16_t>(x + 1)));
        }
        for (std::uint16_t code = 0; code < kAbsMax; ++code) {
            if ((code >= kAbsHat0X && code <= kAbsHat3Y && digital_hat[(code - kAbsHat0X) / 2]) || !bit_is_set(abs_bits, code)) continue;
            if (!add_raw_axis(desc, code, query_abs_range(fd, abs_bits, code))) break;
        }
    }
    if (ioctl_retry_eintr(fd, EVIOCGPROP(sizeof(prop_bits)), prop_bits) >= 0) {
        desc.has_accelerometer_prop = bit_is_set(prop_bits, INPUT_PROP_ACCELEROMETER);
    }
    if (desc.has_ev_ff && ioctl_retry_eintr(fd, EVIOCGBIT(EV_FF, sizeof(ff_bits)), ff_bits) >= 0) {
        int effects = 0;
        if (bit_is_set(ff_bits, FF_RUMBLE) && ioctl_retry_eintr(fd, EVIOCGEFFECTS, &effects) == 0 && effects > 0) {
            desc.has_ff_rumble = true;
        }
    }

    if (!is_gamepad_device(desc)) {
        (void)::close(fd);
        return OpenResult::Opened;
    }

    desc.grabbed_by_other = probe_grabbed(fd);

    NodeEntry* entry = alloc_node_locked(s);
    if (entry == nullptr) {
        (void)::close(fd);
        char msg[160];
        std::snprintf(msg, sizeof(msg), "Linux evdev: more than %u gamepads connected; ignoring %s", kMaxGamepads, path);
        batch.push_diag(core::Severity::Warning, msg);
        return OpenResult::Opened;
    }

    entry->used = true;
    entry->node_id = node_id;
    entry->fd = fd;
    entry->writable = writable;
    entry->has_rumble = desc.has_ff_rumble;

    SinkContext ctx{&s, &batch};
    const EvdevSession::Sink sink = make_sink(ctx);
    if (!s.session.connect(node_id, desc, writable, sink)) {
        close_node_locked(*entry);
        char msg[160];
        std::snprintf(msg, sizeof(msg), "Linux evdev: more than %u gamepads connected; ignoring %s", kMaxGamepads, path);
        batch.push_diag(core::Severity::Warning, msg);
        return OpenResult::Opened;
    }

    // Stop rumble on nodes moved to standby and close any node evicted from a full standby table.
    for (const EvdevSession::Standby& st_entry : s.session.standby) {
        if (!st_entry.occupied) continue;
        if (NodeEntry* st_node = find_node_locked(s, st_entry.node_id)) stop_rumble_fd_locked(*st_node);
    }
    for (NodeEntry& n : s.nodes) {
        if (n.used && !s.session.tracks_node(n.node_id)) close_node_locked(n);
    }
    flush_pending_resyncs_locked(s, batch, sink);
    refresh_rumble_capability_locked(s);
    return OpenResult::Opened;
}

void disconnect_node_locked(LinuxGamepadState& s, std::uint32_t node_id, PendingBatch& batch) noexcept {
    SinkContext ctx{&s, &batch};
    const EvdevSession::Sink sink = make_sink(ctx);
    (void)s.session.disconnect(node_id, sink);
    if (NodeEntry* entry = find_node_locked(s, node_id)) close_node_locked(*entry);
    flush_pending_resyncs_locked(s, batch, sink);
    refresh_rumble_capability_locked(s);
}

void scan_dev_input_locked(LinuxGamepadState& s, PendingBatch& batch, bool emit_startup_diags) noexcept {
    DIR* dir = detail::open_directory("/dev/input");
    if (dir == nullptr) {
        if (emit_startup_diags) {
            batch.push_diag(core::Severity::Info, "Linux evdev: /dev/input unavailable; hardware gamepads disabled");
        }
        return;
    }
    std::uint32_t event_ids[256] = {};
    std::size_t event_count = 0;
    while (const struct dirent* ent = detail::next_entry(dir)) {
        std::uint32_t id = 0;
        if (parse_event_node_id(ent->d_name, id) && event_count < std::size(event_ids)) {
            event_ids[event_count++] = id;
        }
    }
    (void)::closedir(dir);
    std::sort(event_ids, event_ids + event_count);

    if (!emit_startup_diags && event_count < std::size(event_ids)) {
        std::uint32_t stale[kMaxTrackedNodes] = {};
        std::size_t stale_count = 0;
        for (const NodeEntry& n : s.nodes) {
            if (n.used && !std::binary_search(event_ids, event_ids + event_count, n.node_id)) {
                stale[stale_count++] = n.node_id;
            }
        }
        for (std::size_t i = 0; i < stale_count; ++i) disconnect_node_locked(s, stale[i], batch);
    }

    std::size_t opened = 0;
    std::size_t denied = 0;
    for (std::size_t i = 0; i < event_count; ++i) {
        const OpenResult res = probe_node_locked(s, event_ids[i], batch);
        if (res == OpenResult::Opened) ++opened;
        else if (res == OpenResult::Denied) ++denied;
    }
    if (emit_startup_diags && event_count > 0 && opened == 0 && denied == event_count) {
        const core::Severity sev = has_display() ? core::Severity::Warning : core::Severity::Info;
        batch.push_diag(sev, "Linux evdev: permission denied on all /dev/input/event* nodes; check input group or uaccess rules");
    }
}

void drain_inotify_locked(LinuxGamepadState& s, PendingBatch& batch) noexcept {
    if (s.inotify_fd < 0) return;
    alignas(struct inotify_event) unsigned char buf[4096];
    bool overflowed = false;
    for (;;) {
        const ssize_t n = ::read(s.inotify_fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;
        const std::size_t bytes = static_cast<std::size_t>(n);
        std::size_t off = 0;
        while (off + sizeof(struct inotify_event) <= bytes) {
            struct inotify_event ev{};
            std::memcpy(&ev, buf + off, sizeof(ev));
            const std::size_t name_off = off + sizeof(ev);
            const std::size_t step = sizeof(ev) + static_cast<std::size_t>(ev.len);
            if (off + step > bytes) break;
            if ((ev.mask & static_cast<std::uint32_t>(IN_Q_OVERFLOW)) != 0u) overflowed = true;
            if (ev.len > 0) {
                const char* name = reinterpret_cast<const char*>(buf + name_off);
                const void* nul = std::memchr(name, '\0', ev.len);
                std::uint32_t node_id = 0;
                if (nul != nullptr &&
                    parse_event_node_id(std::string_view(name, static_cast<std::size_t>(static_cast<const char*>(nul) - name)), node_id)) {
                    if ((ev.mask & static_cast<std::uint32_t>(IN_DELETE)) != 0u) disconnect_node_locked(s, node_id, batch);
                    else if ((ev.mask & static_cast<std::uint32_t>(IN_CREATE | IN_ATTRIB)) != 0u) (void)probe_node_locked(s, node_id, batch);
                }
            }
            off += step;
        }
    }
    if (overflowed) scan_dev_input_locked(s, batch, false);
}

void poll_active_slots_locked(LinuxGamepadState& s, PendingBatch& batch) noexcept {
    std::uint32_t active_nodes[kMaxGamepads] = {};
    std::size_t active_count = 0;
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        if (s.session.active[i].occupied) active_nodes[active_count++] = s.session.active[i].node_id;
    }

    SinkContext ctx{&s, &batch};
    const EvdevSession::Sink sink = make_sink(ctx);
    struct input_event ev_buf[64];
    RawEvent raw_buf[64];

    for (std::size_t idx = 0; idx < active_count; ++idx) {
        const std::uint32_t node_id = active_nodes[idx];
        const NodeEntry* node = find_node_locked(s, node_id);
        if (node == nullptr || node->fd < 0) continue;

        std::size_t total = 0;
        bool disconnected = false;
        while (total < kMaxEventsPerSlotPerPoll) {
            const ssize_t n = ::read(node->fd, ev_buf, sizeof(ev_buf));
            if (n < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                disconnected = true;
                break;
            }
            if (n == 0) { disconnected = true; break; }
            const std::size_t count = static_cast<std::size_t>(n) / sizeof(struct input_event);
            if (count == 0) break;
            for (std::size_t k = 0; k < count; ++k) {
                raw_buf[k] = RawEvent{ev_buf[k].type, ev_buf[k].code, ev_buf[k].value};
            }
            (void)s.session.apply_events(node_id, std::span<const RawEvent>(raw_buf, count), sink);
            total += count;
            if (count < std::size(ev_buf)) break;
        }
        if (disconnected) {
            disconnect_node_locked(s, node_id, batch);
            continue;
        }
        const std::uint32_t slot = s.session.slot_of(node_id);
        if (slot < kMaxGamepads && s.session.active[slot].translator.syn_dropped) {
            resync_slot_locked(s, slot, sink);
        }
    }
}

}  // namespace

void linux_init_gamepads() noexcept {
    LinuxGamepadState& s = state();
    PendingBatch batch;
    bool did_init = false;
    {
        std::lock_guard lock(s.mutex);
        if (s.initialized) return;
        s.initialized = true;
        did_init = true;

        s.inotify_fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (s.inotify_fd >= 0) {
            s.inotify_wd = ::inotify_add_watch(s.inotify_fd, "/dev/input", IN_CREATE | IN_ATTRIB | IN_DELETE);
            if (s.inotify_wd < 0) {
                (void)::close(s.inotify_fd);
                s.inotify_fd = -1;
            }
        }

        scan_dev_input_locked(s, batch, true);
        refresh_rumble_capability_locked(s);
    }
    if (did_init) flush_batch(batch);
}

void linux_poll_gamepads() {
    JAGE_PROFILE_ZONE("platform.evdev_poll", "platform");
    linux_init_gamepads();
    LinuxGamepadState& s = state();
    PendingBatch batch;
    {
        std::lock_guard lock(s.mutex);
        if (!s.initialized) return;
        drain_inotify_locked(s, batch);
        if (const std::uint64_t generation = controller_map::generation(); generation != s.mapping_generation) {
            // the project's rows changed: the pads take their rows again, and a new row may name a node that was no pad
            s.mapping_generation = generation;
            SinkContext ctx{&s, &batch};
            const EvdevSession::Sink sink = make_sink(ctx);
            s.session.remap(sink);
            for (NodeEntry& n : s.nodes) {
                if (n.used && !s.session.tracks_node(n.node_id)) close_node_locked(n);
            }
            for (std::uint32_t i = 0; i < kMaxGamepads; ++i) resync_slot_locked(s, i, sink);
            scan_dev_input_locked(s, batch, false);
        }
        if (s.session.active_count() == 0 && s.session.standby_count() > 0 && !s.session.has_active_steam_input()) {
            SinkContext ctx{&s, &batch};
            const EvdevSession::Sink sink = make_sink(ctx);
            if (s.session.reprobe_standby(sink)) {
                flush_pending_resyncs_locked(s, batch, sink);
                refresh_rumble_capability_locked(s);
            }
        }
        poll_active_slots_locked(s, batch);
    }
    flush_batch(batch);
}

void linux_set_gamepad_rumble(std::uint32_t index, float low, float high) noexcept {
    if (index >= kMaxGamepads) return;
    linux_init_gamepads();
    LinuxGamepadState& s = state();
    PendingDiag diag;
    bool emit_diag = false;
    bool lost_rumble = false;
    GamepadInfo lost_info;
    {
        std::lock_guard lock(s.mutex);
        if (!s.initialized || !s.session.active[index].occupied) return;
        NodeEntry* node = find_node_locked(s, s.session.active[index].node_id);
        if (node == nullptr || node->fd < 0) return;

        const RumbleCommand cmd = encode_rumble(node->has_rumble, node->writable, low, high);
        if (!cmd.supported) return;
        if (!cmd.play) {
            stop_rumble_fd_locked(*node);
            return;
        }

        const std::int64_t now_ns = monotonic_ns();
        const bool unchanged = node->ff_playing && node->ff_effect_id >= 0 &&
                               node->last_strong == cmd.strong_magnitude &&
                               node->last_weak == cmd.weak_magnitude &&
                               (now_ns - node->ff_refresh_ns) < kRumbleRefreshNs;
        if (unchanged) return;

        struct ff_effect effect{};
        effect.type = FF_RUMBLE;
        effect.id = node->ff_effect_id;
        effect.u.rumble.strong_magnitude = cmd.strong_magnitude;
        effect.u.rumble.weak_magnitude = cmd.weak_magnitude;
        effect.replay.length = 5000;
        effect.replay.delay = 0;

        if (upload_effect(node->fd, &effect) < 0) {
            const int err = errno;
            if (err == EOPNOTSUPP || err == ENOSPC || err == EPERM || err == EACCES) {
                node->has_rumble = false;
                s.session.active[index].translator.desc.has_ff_rumble = false;
                lost_info = make_gamepad_info(s.session.active[index].translator.desc);
                lost_rumble = true;
                refresh_rumble_capability_locked(s);
                if (!node->rumble_error_logged) {
                    node->rumble_error_logged = true;
                    diag.severity = core::Severity::Info;
                    std::snprintf(diag.message, sizeof(diag.message),
                                  "Linux evdev: FF_RUMBLE unsupported on slot %u (/dev/input/event%u, errno %d)",
                                  index, node->node_id, err);
                    emit_diag = true;
                }
            }
        } else {
            node->ff_effect_id = effect.id;
            struct input_event play{};
            play.type = EV_FF;
            play.code = static_cast<std::uint16_t>(node->ff_effect_id);
            play.value = 1;
            if (write_input_event(node->fd, play)) {
                node->ff_playing = true;
                node->last_strong = cmd.strong_magnitude;
                node->last_weak = cmd.weak_magnitude;
                node->ff_refresh_ns = now_ns;
            }
        }
    }
    if (lost_rumble) backend::set_gamepad_info(index, lost_info);
    if (emit_diag) core::emit(diag.severity, "platform", diag.message);
}

void linux_shutdown_gamepads() noexcept {
    LinuxGamepadState& s = state();
    PendingBatch batch;
    bool had_init = false;
    {
        std::lock_guard lock(s.mutex);
        if (!s.initialized) return;
        had_init = true;
        for (NodeEntry& node : s.nodes) {
            if (node.used) close_node_locked(node);
        }
        SinkContext ctx{&s, &batch};
        s.session.shutdown(make_sink(ctx));
        if (s.inotify_fd >= 0) {
            (void)::close(s.inotify_fd);
            s.inotify_fd = -1;
            s.inotify_wd = -1;
        }
        s.initialized = false;
        s.any_rumble_capable.store(false, std::memory_order_release);
    }
    if (had_init) flush_batch(batch);
}

namespace linux_testing {

bool adopt(std::uint32_t node_id, int fd, const DeviceDescriptor& desc) noexcept {
    LinuxGamepadState& s = state();
    PendingBatch batch;
    bool connected = false;
    {
        std::lock_guard lock(s.mutex);
        s.initialized = true;
        NodeEntry* entry = alloc_node_locked(s);
        if (entry == nullptr || s.session.tracks_node(node_id)) return false;
        entry->used = true;
        entry->node_id = node_id;
        entry->fd = fd;
        entry->writable = true;
        entry->has_rumble = desc.has_ff_rumble;
        SinkContext ctx{&s, &batch};
        const EvdevSession::Sink sink = make_sink(ctx);
        connected = s.session.connect(node_id, desc, true, sink);
        if (!connected) *entry = NodeEntry{};
        refresh_rumble_capability_locked(s);
    }
    flush_batch(batch);
    return connected;
}

void forget(std::uint32_t node_id) noexcept {
    LinuxGamepadState& s = state();
    PendingBatch batch;
    {
        std::lock_guard lock(s.mutex);
        disconnect_node_locked(s, node_id, batch);
    }
    flush_batch(batch);
}

void answer_uploads(int (*upload)(int fd, void* effect) noexcept) noexcept { g_upload = upload; }

}  // namespace linux_testing

CapabilityInfo linux_haptics_capability() noexcept {
    linux_init_gamepads();
    if (state().any_rumble_capable.load(std::memory_order_acquire)) return {true, "evdev-ff", ""};
    return {false, "evdev-ff", "no connected controller supports Linux force-feedback rumble"};
}

}  // namespace jage::platform
