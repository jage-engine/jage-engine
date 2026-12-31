// Android gamepads: the input queue's key and motion events of pad devices, InputDevice for identity and vibrators (manual 04, "Gamepads on Android").
#include <android/api-level.h>
#include <android/input.h>
#include <android/keycodes.h>

#include <algorithm>
#include <iterator>
#include <mutex>
#include <string>

#include "../linux/linux_gamepad_translate.hpp"
#include "android_gamepad.hpp"
#include "android_internal.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/java.hpp"
#include "jage/platform/time.hpp"

namespace jage::platform::android {
namespace {

namespace jv = jage::platform::java;

static_assert(kSourceClassButton == AINPUT_SOURCE_CLASS_BUTTON && kSourceClassJoystick == AINPUT_SOURCE_CLASS_JOYSTICK);
static_assert(kSourceDpad == AINPUT_SOURCE_DPAD && kSourceGamepad == AINPUT_SOURCE_GAMEPAD && kSourceJoystick == AINPUT_SOURCE_JOYSTICK);
static_assert(kPadKeyDpadUp == AKEYCODE_DPAD_UP && kPadKeyDpadDown == AKEYCODE_DPAD_DOWN && kPadKeyDpadLeft == AKEYCODE_DPAD_LEFT);
static_assert(kPadKeyDpadRight == AKEYCODE_DPAD_RIGHT && kPadKeyDpadCenter == AKEYCODE_DPAD_CENTER);
static_assert(kPadKeyA == AKEYCODE_BUTTON_A && kPadKeyB == AKEYCODE_BUTTON_B && kPadKeyC == AKEYCODE_BUTTON_C && kPadKeyX == AKEYCODE_BUTTON_X);
static_assert(kPadKeyY == AKEYCODE_BUTTON_Y && kPadKeyZ == AKEYCODE_BUTTON_Z && kPadKeyL1 == AKEYCODE_BUTTON_L1 && kPadKeyR1 == AKEYCODE_BUTTON_R1);
static_assert(kPadKeyL2 == AKEYCODE_BUTTON_L2 && kPadKeyR2 == AKEYCODE_BUTTON_R2 && kPadKeyThumbL == AKEYCODE_BUTTON_THUMBL && kPadKeyThumbR == AKEYCODE_BUTTON_THUMBR);
static_assert(kPadKeyStart == AKEYCODE_BUTTON_START && kPadKeySelect == AKEYCODE_BUTTON_SELECT && kPadKeyMode == AKEYCODE_BUTTON_MODE);
static_assert(kPadKey1 == AKEYCODE_BUTTON_1 && kPadKey16 == AKEYCODE_BUTTON_16 && kPadKeyBack == AKEYCODE_BACK && kPadKeyMenu == AKEYCODE_MENU);
static_assert(std::size(kPadMaskKeys) == kPadMaskKeyCount);
static_assert(kAxisX == AMOTION_EVENT_AXIS_X && kAxisY == AMOTION_EVENT_AXIS_Y && kAxisZ == AMOTION_EVENT_AXIS_Z && kAxisRx == AMOTION_EVENT_AXIS_RX);
static_assert(kAxisRy == AMOTION_EVENT_AXIS_RY && kAxisRz == AMOTION_EVENT_AXIS_RZ && kAxisHatX == AMOTION_EVENT_AXIS_HAT_X && kAxisHatY == AMOTION_EVENT_AXIS_HAT_Y);
static_assert(kAxisLTrigger == AMOTION_EVENT_AXIS_LTRIGGER && kAxisRTrigger == AMOTION_EVENT_AXIS_RTRIGGER && kAxisThrottle == AMOTION_EVENT_AXIS_THROTTLE);
static_assert(kAxisRudder == AMOTION_EVENT_AXIS_RUDDER && kAxisWheel == AMOTION_EVENT_AXIS_WHEEL && kAxisGas == AMOTION_EVENT_AXIS_GAS && kAxisBrake == AMOTION_EVENT_AXIS_BRAKE);
static_assert(std::size(kPadAxes) == kPadAxisCount);

constexpr std::int64_t kListEveryNs = 250'000'000;       // the system's device list is read four times a second
constexpr std::int64_t kRumbleMs = 60'000;               // one vibration lasts this long and is started again before it ends
constexpr std::int64_t kRumbleRenewNs = 50'000'000'000;
constexpr std::size_t kMaxDevices = 64;  // a longer device list is not read, so every device that is no pad is remembered

// android.view.InputDevice, android.os.Vibrator and VibrationEffect, found once
struct Members {
    bool tried = false, ok = false;
    jv::Handle device_class = 0, effect_class = 0;
    jv::Member ids = 0, get = 0, sources = 0, vendor = 0, product = 0, name = 0, has_keys = 0, range = 0, range_min = 0, range_span = 0;
    jv::Member check_permission = 0;
    int may_vibrate = -1;  // the app holds VIBRATE: 1, 0, or -1 while not asked
    jv::Member manager = 0, manager_ids = 0, manager_vibrator = 0, vibrator = 0, has_vibrator = 0;
    jv::Member vibrate_effect = 0, vibrate_ms = 0, cancel = 0, one_shot = 0;
};

struct Vibrators {
    jv::Ref motor[2];
    std::uint8_t amplitude[2] = {};  // what each motor plays
    std::uint8_t wanted[2] = {};     // what the last rumble call asked for; the poll makes the Java calls
    std::int64_t renew_ns = 0;
};

struct State {
    std::mutex mutex;
    PadSession session;
    JoystickTracker joysticks;
    Vibrators vibrators[kMaxGamepads];
    Members members;
    std::int32_t others[kMaxDevices] = {};  // devices that were asked and are no pads
    std::size_t other_count = 0;
    std::int32_t waiting[kMaxDevices] = {};  // pads that found every slot taken: asked again when one is free
    std::size_t waiting_count = 0;
    bool long_list_said = false;
    std::int64_t listed_ns = 0;
    std::uint64_t generation = 0;
    bool refused_reported = false;
};

State& state() {
    static State s;
    return s;
}

bool method(jv::Handle cls, jv::MemberKind kind, std::string_view name, std::string_view descriptor, jv::Member& out) {
    return jv::find_member(cls, kind, name, descriptor, out) == jv::Status::Ok;
}

bool resolve(Members& m) {
    if (m.tried) return m.ok;
    if (!jv::available()) return false;  // asked again once the activity is there
    m.tried = true;
    jv::Handle vibrator_class = 0, manager_class = 0;
    if (jv::find_class("android.view.InputDevice", m.device_class) != jv::Status::Ok) return false;
    using K = jv::MemberKind;
    m.ok = method(m.device_class, K::StaticMethod, "getDeviceIds", "()[I", m.ids) &&
           method(m.device_class, K::StaticMethod, "getDevice", "(I)Landroid/view/InputDevice;", m.get) &&
           method(m.device_class, K::Method, "getSources", "()I", m.sources) && method(m.device_class, K::Method, "getVendorId", "()I", m.vendor) &&
           method(m.device_class, K::Method, "getProductId", "()I", m.product) && method(m.device_class, K::Method, "getName", "()Ljava/lang/String;", m.name) &&
           method(m.device_class, K::Method, "hasKeys", "([I)[Z", m.has_keys) &&
           method(m.device_class, K::Method, "getMotionRange", "(II)Landroid/view/InputDevice$MotionRange;", m.range) &&
           method(m.device_class, K::Method, "getVibrator", "()Landroid/os/Vibrator;", m.vibrator);
    if (!m.ok) return false;
    jv::Handle range_class = 0, context_class = 0;
    if (jv::find_class("android.view.InputDevice$MotionRange", range_class) == jv::Status::Ok) {
        const jv::Ref ref(range_class);
        (void)method(range_class, K::Method, "getMin", "()F", m.range_min);
        (void)method(range_class, K::Method, "getRange", "()F", m.range_span);
    }
    if (jv::find_class("android.content.Context", context_class) == jv::Status::Ok) {
        const jv::Ref ref(context_class);
        (void)method(context_class, K::Method, "checkSelfPermission", "(Ljava/lang/String;)I", m.check_permission);
    }
    // the vibrators are a pad's extra: without them rumble answers unsupported
    if (jv::find_class("android.os.Vibrator", vibrator_class) == jv::Status::Ok) {
        const jv::Ref ref(vibrator_class);
        (void)method(vibrator_class, K::Method, "hasVibrator", "()Z", m.has_vibrator);
        (void)method(vibrator_class, K::Method, "cancel", "()V", m.cancel);
        (void)method(vibrator_class, K::Method, "vibrate", "(J)V", m.vibrate_ms);
        if (android_get_device_api_level() >= 26) (void)method(vibrator_class, K::Method, "vibrate", "(Landroid/os/VibrationEffect;)V", m.vibrate_effect);
    }
    if (android_get_device_api_level() >= 26 && jv::find_class("android.os.VibrationEffect", m.effect_class) == jv::Status::Ok)
        (void)method(m.effect_class, K::StaticMethod, "createOneShot", "(JI)Landroid/os/VibrationEffect;", m.one_shot);
    if (android_get_device_api_level() >= 31 && jv::find_class("android.os.VibratorManager", manager_class) == jv::Status::Ok) {
        const jv::Ref ref(manager_class);
        if (method(m.device_class, K::Method, "getVibratorManager", "()Landroid/os/VibratorManager;", m.manager)) {
            (void)method(manager_class, K::Method, "getVibratorIds", "()[I", m.manager_ids);
            (void)method(manager_class, K::Method, "getVibrator", "(I)Landroid/os/Vibrator;", m.manager_vibrator);
        }
    }
    return true;
}

std::int32_t int_of(jv::Member m, jv::Handle target) {
    jv::Result r;
    return jv::call(m, target, {}, r) == jv::Status::Ok ? static_cast<std::int32_t>(r.as_integer()) : 0;
}

bool usable(const Members& m, jv::Handle vibrator) {
    jv::Result r;
    return vibrator != 0 && m.has_vibrator != 0 && m.cancel != 0 && jv::call(m.has_vibrator, vibrator, {}, r) == jv::Status::Ok && r.as_bool();
}

// Context.checkSelfPermission(VIBRATE): asked once; an app without it drives no vibrator
bool may_vibrate(Members& m) {
    if (m.may_vibrate >= 0) return m.may_vibrate == 1;
    jv::Handle activity = 0;
    if (m.check_permission == 0 || jv::activity(activity) != jv::Status::Ok) return false;
    const jv::Ref ref(activity);
    const jv::Value arg = jv::Value::string("android.permission.VIBRATE");
    jv::Result answer;
    if (jv::call(m.check_permission, activity, {&arg, 1}, answer) != jv::Status::Ok) return false;
    m.may_vibrate = answer.as_integer() == 0 ? 1 : 0;
    if (m.may_vibrate == 0) core::emit(core::Severity::Info, "platform", "gamepad rumble is off: the app has no VIBRATE permission (player.haptics is false)");
    return m.may_vibrate == 1;
}

// the device's vibrators: the manager's from API 31, in its order, else the one of getVibrator
std::uint8_t take_vibrators(Members& m, jv::Handle device, Vibrators& out) {
    out = Vibrators{};
    std::uint8_t count = 0;
    if (!may_vibrate(m)) return 0;
    if (m.manager != 0 && m.manager_ids != 0 && m.manager_vibrator != 0) {
        jv::Result manager;
        if (jv::call(m.manager, device, {}, manager) == jv::Status::Ok && !manager.is_null()) {
            const jv::Ref manager_ref(manager.as_object());
            jv::Result ids;
            std::int32_t id[2] = {};
            std::size_t n = 0;
            if (jv::call(m.manager_ids, manager_ref.get(), {}, ids) == jv::Status::Ok)
                for (const std::int32_t v : ids.elements<std::int32_t>())
                    if (n < 2) id[n++] = v;
            for (std::size_t i = 0; i < n; ++i) {
                const jv::Value arg = jv::Value::int_(id[i]);
                jv::Result v;
                if (jv::call(m.manager_vibrator, manager_ref.get(), {&arg, 1}, v) != jv::Status::Ok || v.is_null()) continue;
                jv::Ref ref(v.as_object());
                if (usable(m, ref.get())) out.motor[count++] = std::move(ref);
            }
            return count;
        }
    }
    jv::Result v;
    if (jv::call(m.vibrator, device, {}, v) != jv::Status::Ok || v.is_null()) return 0;
    jv::Ref ref(v.as_object());
    if (usable(m, ref.get())) out.motor[count++] = std::move(ref);
    return count;
}

bool describe(State& s, std::int32_t id, PadDescriptor& out, Vibrators& vibrators) {
    Members& m = s.members;
    const jv::Value arg = jv::Value::int_(id);
    jv::Result device;
    if (jv::call(m.get, 0, {&arg, 1}, device) != jv::Status::Ok || device.is_null()) return false;
    const jv::Ref ref(device.as_object());
    out = PadDescriptor{};
    out.device = id;
    out.sources = int_of(m.sources, ref.get());
    if ((out.sources & kSourceClassJoystick) == 0 && (out.sources & kSourceGamepad) != kSourceGamepad) return true;  // no pad: nothing more is asked
    out.vendor = static_cast<std::uint16_t>(int_of(m.vendor, ref.get()));
    out.product = static_cast<std::uint16_t>(int_of(m.product, ref.get()));
    jv::Result name;
    if (jv::call(m.name, ref.get(), {}, name) == jv::Status::Ok) linux_evdev::copy_utf8_name(name.as_utf8(), out.name);
    const jv::Value keys = jv::Value::array(std::span<const std::int32_t>(kPadMaskKeys));
    jv::Result has;
    bool present[kPadMaskKeyCount] = {};
    if (jv::call(m.has_keys, ref.get(), {&keys, 1}, has) == jv::Status::Ok && has.size() == kPadMaskKeyCount) {
        const std::span<const bool> answers = has.elements<bool>();
        std::copy(answers.begin(), answers.end(), present);
    }
    out.has_south = present[0];
    // an axis of the device's joystick source; its range where the caller wants it
    const auto axis_range = [&](std::int32_t axis, PadAxisRange* into) {
        const jv::Value args[] = {jv::Value::int_(axis), jv::Value::int_(kSourceJoystick)};
        jv::Result range;
        if (jv::call(m.range, ref.get(), args, range) != jv::Status::Ok || range.is_null()) return false;
        const jv::Ref range_ref(range.as_object());
        jv::Result low, span;
        if (into != nullptr && m.range_min != 0 && m.range_span != 0 && jv::call(m.range_min, range_ref.get(), {}, low) == jv::Status::Ok &&
            jv::call(m.range_span, range_ref.get(), {}, span) == jv::Status::Ok) {
            into->minimum = static_cast<float>(low.as_real());
            into->span = static_cast<float>(span.as_real());
        }
        return true;
    };
    for (std::uint32_t i = 0; i < kPadAxisCount; ++i)
        if (axis_range(kPadAxes[i], &out.range[i])) out.axes |= std::uint64_t{1} << i;
    const bool hat_x = axis_range(kAxisHatX, nullptr), hat_y = axis_range(kAxisHatY, nullptr);
    out.has_hat = hat_x && hat_y;
    out.button_mask = pad_button_mask(present, out.has_hat);
    if (pad_claims(out)) out.vibrators = take_vibrators(m, ref.get(), vibrators);
    return true;
}

bool is_other(const State& s, std::int32_t id) noexcept {
    return std::find(s.others, s.others + s.other_count, id) != s.others + s.other_count;
}

void drop_joystick(State& s, std::int32_t id) {
    const std::uint32_t slot = release_joystick(s.joysticks, id);
    if (slot == kNoJoystick) return;
    backend::set_joystick(slot, JoystickState{});
    core::emit(core::Severity::Info, "platform", "joystick slot " + std::to_string(slot) + ": its input device left");
}

// a device no pad takes: a stick takes a joystick slot; false when all are taken, and it is asked again at the next list
bool take_joystick(State& s, const PadDescriptor& desc) {
    if (!is_joystick(desc)) return true;
    const bool known = s.joysticks.slots.find(static_cast<std::uint64_t>(desc.device)) != kNoJoystick;
    const std::uint32_t slot = admit_joystick(s.joysticks, desc.device);
    if (slot == kNoJoystick) return false;
    if (known) return true;
    backend::set_joystick(slot, s.joysticks.states[slot]);
    core::emit(core::Severity::Info, "platform", "joystick slot " + std::to_string(slot) + ": input device " + std::to_string(desc.device) + " connected (" + desc.name + ")");
    return true;
}

// a device seen for the first time: a pad takes its slot, any other is remembered; a pad no slot is free for is asked again at the next list
void meet(State& s, std::int32_t id, const pads::Sink& sink) {
    if (s.session.slot_of(id) != PadSession::kNoSlot || is_other(s, id) || !resolve(s.members)) return;
    std::int32_t* const waiting_end = s.waiting + s.waiting_count;
    std::int32_t* const waits = std::find(s.waiting, waiting_end, id);
    if (waits != waiting_end && !s.session.has_free_slot(sink)) return;
    PadDescriptor desc;
    Vibrators vibrators;
    if (!describe(s, id, desc, vibrators)) return;
    if (pad_claims(desc)) drop_joystick(s, id);  // a new row makes a pad of it
    if (!s.session.connect(desc, sink)) {
        if (!pad_claims(desc)) {
            if (take_joystick(s, desc) && s.other_count < kMaxDevices) s.others[s.other_count++] = id;
        } else if (waits == waiting_end && s.waiting_count < kMaxDevices) {
            s.waiting[s.waiting_count++] = id;
        }
        return;
    }
    if (waits != waiting_end) {
        std::copy(waits + 1, waiting_end, waits);
        --s.waiting_count;
    }
    const std::uint32_t slot = s.session.slot_of(id);
    s.vibrators[slot] = std::move(vibrators);
    core::emit(core::Severity::Info, "platform", "gamepad slot " + std::to_string(slot) + ": input device " + std::to_string(id) + " connected (" + desc.name + ")");
}

// The system's device list, ascending by id: pads that left end, new ones take the lowest free slots in that order, and what is remembered of devices that left is dropped.
void read_devices(State& s, const pads::Sink& sink) {
    if (!resolve(s.members)) return;
    s.listed_ns = monotonic_ns();
    jv::Result ids;
    if (jv::call(s.members.ids, 0, {}, ids) != jv::Status::Ok) return;
    const std::span<const std::int32_t> listed = ids.elements<std::int32_t>();
    if (listed.size() > kMaxDevices) {
        if (!s.long_list_said) core::emit(core::Severity::Warning, "platform", "gamepads: the system lists " + std::to_string(listed.size()) + " input devices, more than the " + std::to_string(kMaxDevices) + " that are read; no pad connects or leaves until the list is shorter");
        s.long_list_said = true;
        return;
    }
    s.long_list_said = false;
    std::int32_t devices[kMaxDevices];
    std::copy(listed.begin(), listed.end(), devices);  // the result's elements last until the thread's next Java call
    std::sort(devices, devices + listed.size());
    const std::span<const std::int32_t> present(devices, listed.size());
    s.session.retain(present, sink);
    for (std::uint32_t i = 0; i < kMaxJoysticks; ++i) {
        if (!s.joysticks.slots.occupied[i]) continue;
        const auto id = static_cast<std::int32_t>(s.joysticks.slots.keys[i]);
        if (!std::binary_search(present.begin(), present.end(), id)) drop_joystick(s, id);
    }
    s.other_count = static_cast<std::size_t>(std::remove_if(s.others, s.others + s.other_count, [&](std::int32_t id) { return !std::binary_search(present.begin(), present.end(), id); }) - s.others);
    s.waiting_count = static_cast<std::size_t>(std::remove_if(s.waiting, s.waiting + s.waiting_count, [&](std::int32_t id) { return !std::binary_search(present.begin(), present.end(), id); }) - s.waiting);
    for (const std::int32_t id : present) meet(s, id, sink);
}

void cancel_motors(State& s, std::uint32_t slot) {
    Vibrators& v = s.vibrators[slot];
    for (std::size_t i = 0; i < 2; ++i) {
        jv::Result unused;
        if (v.motor[i].get() != 0 && v.amplitude[i] != 0 && s.members.cancel != 0) (void)jv::call(s.members.cancel, v.motor[i].get(), {}, unused);
    }
    v = Vibrators{};
}

void drive(State& s, std::uint32_t slot, const PadRumble& r, bool renew) {
    const Members& m = s.members;
    Vibrators& v = s.vibrators[slot];
    for (std::uint8_t i = 0; i < r.count; ++i) {
        if (v.motor[i].get() == 0 || (!renew && v.amplitude[i] == r.amplitude[i])) continue;
        jv::Result unused;
        jv::Status status = jv::Status::Ok;
        if (r.amplitude[i] == 0) {
            status = jv::call(m.cancel, v.motor[i].get(), {}, unused);
        } else if (m.vibrate_effect != 0 && m.one_shot != 0) {
            const jv::Value shot[] = {jv::Value::long_(kRumbleMs), jv::Value::int_(r.amplitude[i])};
            jv::Result effect;
            status = jv::call(m.one_shot, 0, shot, effect);
            if (status == jv::Status::Ok && !effect.is_null()) {
                const jv::Ref effect_ref(effect.as_object());
                const jv::Value arg = jv::Value::object(effect_ref.get());
                status = jv::call(m.vibrate_effect, v.motor[i].get(), {&arg, 1}, unused);
            }
        } else if (m.vibrate_ms != 0) {
            const jv::Value arg = jv::Value::long_(kRumbleMs);
            status = jv::call(m.vibrate_ms, v.motor[i].get(), {&arg, 1}, unused);
        }
        if (status == jv::Status::Exception) {
            // the system refused the vibration: the pad has no rumble from here on
            s.session.slots[slot].desc.vibrators = 0;
            backend::set_gamepad_info(slot, pad_info(s.session.slots[slot].desc));
            v = Vibrators{};
            if (!s.refused_reported) core::emit(core::Severity::Info, "platform", "gamepad rumble is not supported: " + jv::last_error().exception_class + " " + jv::last_error().message);
            s.refused_reported = true;
            return;
        }
        v.amplitude[i] = r.amplitude[i];
    }
    v.renew_ns = monotonic_ns() + kRumbleRenewNs;
}

pads::Sink sink_of(State& s) noexcept {
    pads::Sink sink = pads::core_sink();
    sink.user = &s;
    sink.on_disconnect = [](std::uint32_t slot, void* user) noexcept {
        cancel_motors(*static_cast<State*>(user), slot);  // a pad that ends while it rumbles is stopped
        core::emit(core::Severity::Info, "platform", "gamepad slot " + std::to_string(slot) + ": its input device left");
        pads::core_sink().disconnect(slot);
    };
    return sink;
}

float axis_of(const AInputEvent* event, PadAxisSlot slot) { return AMotionEvent_getAxisValue(event, kPadAxes[slot], 0); }

// an event of a device no pad takes: a joystick's axes and its keys BUTTON_1 to BUTTON_16
bool joystick_input(State& s, const AInputEvent* event, std::int32_t type, std::int32_t source, std::int32_t device) {
    std::uint32_t slot = kNoJoystick;
    if (type == AINPUT_EVENT_TYPE_KEY) {
        const std::int32_t action = AKeyEvent_getAction(event);
        if (action != AKEY_EVENT_ACTION_DOWN && action != AKEY_EVENT_ACTION_UP) return false;
        slot = joystick_key(s.joysticks, PadKey{device, AKeyEvent_getKeyCode(event), action == AKEY_EVENT_ACTION_DOWN});
    } else if (type == AINPUT_EVENT_TYPE_MOTION && (source & kSourceClassJoystick) != 0) {
        PadMotion m;
        m.device = device;
        for (const PadAxisSlot axis : {kSlotX, kSlotY, kSlotZ, kSlotRz, kSlotThrottle, kSlotRudder}) m.axes[axis] = axis_of(event, axis);
        m.hat_x = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_HAT_X, 0);
        m.hat_y = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_HAT_Y, 0);
        slot = joystick_motion(s.joysticks, m);
    }
    if (slot == kNoJoystick) return false;
    backend::set_joystick(slot, s.joysticks.states[slot]);
    return true;
}

}  // namespace

bool pad_input(const AInputEvent* event) {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    const std::int32_t type = AInputEvent_getType(event);
    const std::int32_t source = AInputEvent_getSource(event);
    const std::int32_t device = AInputEvent_getDeviceId(event);
    const bool pad_source = (source & kSourceClassJoystick) != 0 || (source & kSourceGamepad) == kSourceGamepad;
    const pads::Sink sink = sink_of(s);
    // an event of a device not seen yet: the whole list is read, so the slots do not follow who sent first
    if (pad_source && s.session.slot_of(device) == PadSession::kNoSlot && !is_other(s, device) && monotonic_ns() - s.listed_ns >= kListEveryNs / 5) read_devices(s, sink);
    if (s.session.slot_of(device) == PadSession::kNoSlot) return joystick_input(s, event, type, source, device);
    if (type == AINPUT_EVENT_TYPE_KEY) {
        const std::int32_t action = AKeyEvent_getAction(event);
        if (action != AKEY_EVENT_ACTION_DOWN && action != AKEY_EVENT_ACTION_UP) return false;
        return s.session.key(PadKey{device, AKeyEvent_getKeyCode(event), action == AKEY_EVENT_ACTION_DOWN}, sink);
    }
    if (type != AINPUT_EVENT_TYPE_MOTION || (source & kSourceClassJoystick) == 0) return false;
    if ((AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_MASK) != AMOTION_EVENT_ACTION_MOVE) return true;
    PadMotion m;
    m.device = device;
    if (const std::uint32_t slot = s.session.slot_of(device); slot != PadSession::kNoSlot) {
        const std::uint64_t has = s.session.slots[slot].desc.axes;
        for (std::uint32_t i = 0; i < kPadAxisCount; ++i)
            if ((has >> i) & 1u) m.axes[i] = AMotionEvent_getAxisValue(event, kPadAxes[i], 0);
    }
    m.hat_x = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_HAT_X, 0);
    m.hat_y = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_HAT_Y, 0);
    return s.session.motion(m, sink);
}

void poll_pads() {
    JAGE_PROFILE_ZONE("platform.android_pads_poll", "platform");
    State& s = state();
    const std::lock_guard lock(s.mutex);
    const pads::Sink sink = sink_of(s);
    if (const std::uint64_t g = controller_map::generation(); g != s.generation) {
        s.generation = g;
        s.other_count = s.waiting_count = 0;  // a new row may claim a device that was another
        s.listed_ns = 0;
        s.session.remap(sink);
    }
    const std::int64_t now = monotonic_ns();
    // the Java calls of rumble: one change per motor and poll at most, and the renewal of a vibration that still holds
    for (std::uint32_t i = 0; i < kMaxGamepads; ++i) {
        const Vibrators& v = s.vibrators[i];
        const bool changed = v.wanted[0] != v.amplitude[0] || v.wanted[1] != v.amplitude[1];
        const bool renew = (v.amplitude[0] != 0 || v.amplitude[1] != 0) && now >= v.renew_ns;
        if (!changed && !renew) continue;
        PadRumble r;
        r.supported = true;
        r.count = 2;
        r.amplitude[0] = v.wanted[0];
        r.amplitude[1] = v.wanted[1];
        drive(s, i, r, !changed);
    }
    if (s.listed_ns == 0 || now - s.listed_ns >= kListEveryNs) read_devices(s, sink);
}

void shutdown_pads() noexcept {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    s.session.shutdown(sink_of(s));  // each slot's end stops its motors
    for (std::uint32_t i = 0; i < kMaxJoysticks; ++i)
        if (s.joysticks.slots.occupied[i]) drop_joystick(s, static_cast<std::int32_t>(s.joysticks.slots.keys[i]));
    s.other_count = s.waiting_count = 0;
    s.listed_ns = 0;
}

void set_pad_rumble(std::uint32_t slot, float low, float high) {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    const PadRumble r = s.session.rumble(slot, low, high);
    if (!r.supported) return;
    s.vibrators[slot].wanted[0] = r.amplitude[0];
    s.vibrators[slot].wanted[1] = r.amplitude[1];
}

bool pads_have_vibrators() noexcept {
    State& s = state();
    const std::lock_guard lock(s.mutex);
    return s.session.any_vibrator();
}

}  // namespace jage::platform::android
