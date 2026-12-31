// Gamepads XInput does not drive, read as HID devices through Raw Input (manual 04, "Gamepads XInput does not drive").
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <hidsdi.h>
#include <hidpi.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"
#include "jage/platform/backend.hpp"
#include "jage/platform/thread.hpp"
#include "jage/platform/time.hpp"
#include "../common/controller_map.hpp"
#include "../common/gamepad_sink.hpp"
#include "../linux/linux_gamepad_translate.hpp"
#include "win32_hid_gamepad.hpp"
#include "win32_hid_internal.hpp"
#include "win32_joysticks.hpp"
#include "win32_hid_rumble.hpp"

namespace jage::platform {
namespace {

static_assert(hid::kPageDesktop == HID_USAGE_PAGE_GENERIC && hid::kPageButton == HID_USAGE_PAGE_BUTTON);
static_assert(hid::kUsageJoystick == HID_USAGE_GENERIC_JOYSTICK && hid::kUsageGamepad == HID_USAGE_GENERIC_GAMEPAD);
static_assert(hid::kUsageX == HID_USAGE_GENERIC_X && hid::kUsageRz == HID_USAGE_GENERIC_RZ && hid::kUsageSlider == HID_USAGE_GENERIC_SLIDER);
static_assert(hid::kUsageDial == HID_USAGE_GENERIC_DIAL && hid::kUsageHat == HID_USAGE_GENERIC_HATSWITCH);

constexpr wchar_t kClass[] = L"JageHidGamepads";

struct AxisField {
    std::uint16_t usage = 0;
    std::uint32_t bits = 0;
    bool is_signed = false;
};

struct Device {
    HANDLE handle = nullptr;
    std::wstring path;                     // the interface path the rumble writer opens
    std::vector<std::uint64_t> preparsed;  // the system's parsed report descriptor, kept aligned
    AxisField fields[hid::kMaxAxes];
    std::uint32_t field_count = 0;
};

struct State {
    bool started = false;
    HWND window = nullptr;
    hid::Session session;
    std::vector<Device> devices;
    std::vector<std::uint64_t> input;  // one WM_INPUT's RAWINPUT, kept aligned
    std::uint64_t generation = 0;
};

State& state() {
    static State s;
    return s;
}

// The rumble writer: one thread for the pads of slots 4 to 7 that take an output report, so no write blocks the poll.
constexpr std::uint32_t kHidSlots = kMaxGamepads - hid::kFirstSlot;
constexpr DWORD kWriteWaitMs = 250;

struct Channel {
    std::uint64_t generation = 0;  // 0: no pad to write to
    std::wstring path;
    hid::RumbleFamily family = hid::RumbleFamily::None;
    hid::Link link = hid::Link::Usb;
    std::uint32_t output_length = 0;
};

struct Writer {
    std::mutex mutex;  // guards channels, generations, stops and refused
    Channel channels[kHidSlots];
    std::uint64_t generations = 0;
    std::uint64_t stops[kHidSlots] = {};  // a generation whose pad stays connected: its motors stop before its channel closes
    std::vector<std::wstring> refused;    // interface paths that refused rumble: they say so again when they come back
    bool refusing[kHidSlots] = {};        // the slot's pad refused: the polling thread publishes rumble false
    std::atomic<bool> refusals{false};    // a refusal the polling thread has not published yet
    std::atomic<std::uint32_t> wanted[kHidSlots] = {};   // low | high << 16
    std::atomic<std::uint32_t> replies[kHidSlots] = {};  // the mirrored pad's setup replies the poll read
    std::atomic<bool> closing{false};
    std::atomic<void*> wake{nullptr};  // auto-reset event, made once and kept
    std::atomic<void*> io{nullptr};    // manual-reset event of the overlapped writes, made once and kept
    ThreadHandle thread;               // started and joined by the polling thread
};

Writer& writer() {
    static Writer* w = new Writer;  // never destroyed: no joinable thread meets a static destructor at exit
    return *w;
}

std::uint32_t pack(hid::Amplitudes a) noexcept { return static_cast<std::uint32_t>(a.low) | (static_cast<std::uint32_t>(a.high) << 16); }
hid::Amplitudes unpack(std::uint32_t v) noexcept { return {static_cast<std::uint16_t>(v & 0xFFFFu), static_cast<std::uint16_t>(v >> 16)}; }

void wake_writer(Writer& w) noexcept {
    if (void* e = w.wake.load(std::memory_order_acquire)) (void)::SetEvent(e);
}

struct Open {
    std::uint64_t generation = 0;
    HANDLE file = INVALID_HANDLE_VALUE;
    std::vector<std::uint8_t> buffer;  // the system's output report length, allocated when the pad arrives
    hid::RumbleChannel channel;
    hid::WriteHealth health;
    bool dead = false;
};

void close_open(Open& o) noexcept {
    if (o.file != INVALID_HANDLE_VALUE) ::CloseHandle(o.file);
    o = Open{};
}

// the pad takes no report: its slot says so, unless it left meanwhile; a remembered refusal holds when the same pad comes back
void give_up(Writer& w, std::uint32_t i, Open& o, const char* why, bool remember) {
    o.dead = true;
    {
        std::lock_guard lock(w.mutex);
        if (w.channels[i].generation != o.generation) return;
        if (remember) w.refused.push_back(w.channels[i].path);
        w.refusing[i] = true;
    }
    w.refusals.store(true, std::memory_order_release);
    core::emit(core::Severity::Info, "platform", "gamepad rumble is not supported on slot " + std::to_string(hid::kFirstSlot + i) + ": " + why);
}

hid::WriteOutcome write_report(HANDLE file, HANDLE io, const std::vector<std::uint8_t>& buffer, std::uint32_t report_size) noexcept;

// one report the channel has due: written, or due again after `retry_ns`, or the pad's writes end (WriteHealth)
hid::WriteHealth::Next send(Open& o, HANDLE io, const std::uint8_t (&report)[hid::kMaxOutputReport], std::uint32_t size, bool closing, std::int64_t& retry_ns) noexcept {
    std::memset(o.buffer.data(), 0, o.buffer.size());
    std::memcpy(o.buffer.data(), report, size);
    const hid::WriteOutcome outcome = write_report(o.file, io, o.buffer, size);
    o.channel.written(outcome == hid::WriteOutcome::Written, monotonic_ns());
    return o.health.after(outcome, closing, retry_ns);
}

// a pad that stays connected but leaves its slot: its motors stop, waiting out the mirrored pad's gap and a failed write's retry
void stop_motors(Open& o, HANDLE io, std::uint8_t (&report)[hid::kMaxOutputReport]) noexcept {
    if (o.file == INVALID_HANDLE_VALUE || o.dead || io == nullptr) return;
    for (std::uint32_t round = 0; round < 8; ++round) {
        std::int64_t at = hid::kNoWake;
        const std::uint32_t size = o.channel.next({}, monotonic_ns(), true, report, at);
        if (size != 0 && size <= o.buffer.size()) {
            std::int64_t retry = 0;
            const hid::WriteHealth::Next next = send(o, io, report, size, true, retry);
            if (next == hid::WriteHealth::Next::Go) continue;
            if (next != hid::WriteHealth::Next::Retry) return;
            sleep_ns(retry);
            continue;
        }
        if (at == hid::kNoWake) return;
        sleep_ns(std::max<std::int64_t>(at - monotonic_ns(), 0));
    }
}

void sync_channels(Writer& w, Open (&open)[kHidSlots], HANDLE io, std::uint8_t (&report)[hid::kMaxOutputReport]) {
    for (std::uint32_t i = 0; i < kHidSlots; ++i) {
        Channel copy;
        bool stop = false;
        {
            std::lock_guard lock(w.mutex);
            if (w.channels[i].generation == open[i].generation) continue;
            copy = w.channels[i];
            stop = open[i].generation != 0 && w.stops[i] == open[i].generation;
        }
        if (stop) stop_motors(open[i], io, report);
        close_open(open[i]);
        open[i].generation = copy.generation;
        if (copy.generation == 0) continue;
        open[i].channel.family = copy.family;
        open[i].channel.link = copy.link;
        open[i].buffer.assign(copy.output_length, 0);
        open[i].file = ::CreateFileW(copy.path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (open[i].file == INVALID_HANDLE_VALUE) give_up(w, i, open[i], "the pad does not open for writing", true);
    }
}

// the system may count a padded report as the buffer or as the report itself; write_outcome takes both
hid::WriteOutcome write_report(HANDLE file, HANDLE io, const std::vector<std::uint8_t>& buffer, std::uint32_t report_size) noexcept {
    const auto length = static_cast<std::uint32_t>(buffer.size());
    OVERLAPPED ov{};
    ov.hEvent = io;
    (void)::ResetEvent(io);
    DWORD written = 0;
    if (!::WriteFile(file, buffer.data(), length, nullptr, &ov)) {
        const DWORD error = ::GetLastError();
        if (error != ERROR_IO_PENDING) return hid::write_outcome(false, 0, report_size, length, error);
        if (::WaitForSingleObject(io, kWriteWaitMs) != WAIT_OBJECT_0) {
            (void)::CancelIoEx(file, &ov);
            (void)::GetOverlappedResult(file, &ov, &written, TRUE);
            return hid::write_outcome(false, 0, report_size, length, hid::kWriteTimedOut);
        }
    }
    if (!::GetOverlappedResult(file, &ov, &written, FALSE)) return hid::write_outcome(false, 0, report_size, length, ::GetLastError());
    return hid::write_outcome(true, written, report_size, length, 0);
}

void run_writer(Writer& w) {
    set_current_thread_name("jage-hid-rumble");
    Open open[kHidSlots];
    const HANDLE io = w.io.load(std::memory_order_acquire);
    std::uint8_t report[hid::kMaxOutputReport];
    for (;;) {
        const bool closing = w.closing.load(std::memory_order_acquire);
        sync_channels(w, open, io, report);
        std::int64_t wake = hid::kNoWake;
        bool wrote = false;
        for (std::uint32_t i = 0; i < kHidSlots; ++i) {
            Open& o = open[i];
            if (o.file == INVALID_HANDLE_VALUE || o.dead) continue;
            o.channel.replies |= w.replies[i].exchange(0, std::memory_order_acq_rel);
            std::int64_t at = hid::kNoWake;
            const std::uint32_t size = o.channel.next(unpack(w.wanted[i].load(std::memory_order_acquire)), monotonic_ns(), closing, report, at);
            if (o.channel.failed) {
                give_up(w, i, o, "the pad does not answer its setup", false);
                continue;
            }
            wake = std::min(wake, at);
            if (size == 0 || size > o.buffer.size()) continue;
            std::int64_t retry = 0;
            switch (send(o, io, report, size, closing, retry)) {
                case hid::WriteHealth::Next::Go: wrote = true; break;
                case hid::WriteHealth::Next::Retry: wake = std::min(wake, monotonic_ns() + retry); break;
                case hid::WriteHealth::Next::Quiet: o.dead = true; break;
                case hid::WriteHealth::Next::GiveUp: give_up(w, i, o, "the pad stays out of reach of its output report", false); break;
                case hid::WriteHealth::Next::Refuse: give_up(w, i, o, "the pad refuses its output report", true); break;
            }
        }
        if (wrote) continue;
        if (closing && wake == hid::kNoWake) break;
        const std::int64_t left = wake == hid::kNoWake ? -1 : wake - monotonic_ns();
        const DWORD ms = left < 0 ? (wake == hid::kNoWake ? INFINITE : 0u) : static_cast<DWORD>(std::min<std::int64_t>((left + 999'999) / 1'000'000, 1000));
        (void)::WaitForSingleObject(w.wake.load(std::memory_order_acquire), ms);
    }
    for (Open& o : open) close_open(o);
}

// on the polling thread, after the session gave the pad its slot
void attach_rumble(std::uint32_t slot, const std::wstring& path, const hid::Descriptor& desc) {
    if (slot < hid::kFirstSlot || slot >= kMaxGamepads || !hid::rumble_reaches(desc)) return;
    Writer& w = writer();
    const std::uint32_t i = slot - hid::kFirstSlot;
    w.wanted[i].store(0, std::memory_order_release);
    w.replies[i].store(0, std::memory_order_release);
    if (w.wake.load(std::memory_order_acquire) == nullptr) w.wake.store(::CreateEventW(nullptr, FALSE, FALSE, nullptr), std::memory_order_release);
    if (w.io.load(std::memory_order_acquire) == nullptr) w.io.store(::CreateEventW(nullptr, TRUE, FALSE, nullptr), std::memory_order_release);
    if (w.wake.load(std::memory_order_acquire) == nullptr || w.io.load(std::memory_order_acquire) == nullptr) {
        GamepadInfo info = hid::make_info(desc);
        info.rumble = false;
        backend::set_gamepad_info(slot, info);
        core::emit(core::Severity::Warning, "platform", "gamepad rumble is not supported on slot " + std::to_string(slot) + ": no event for its writer");
        return;
    }
    {
        std::lock_guard lock(w.mutex);
        w.refusing[i] = std::find(w.refused.begin(), w.refused.end(), path) != w.refused.end();
        if (w.refusing[i]) {
            GamepadInfo info = hid::make_info(desc);
            info.rumble = false;
            backend::set_gamepad_info(slot, info);
            return;
        }
        Channel& c = w.channels[i];
        c.generation = ++w.generations;
        c.path = path;
        c.family = desc.rumble;
        c.link = desc.link;
        c.output_length = desc.output_length;
    }
    if (!w.thread.joinable) {
        w.closing.store(false, std::memory_order_release);
        if (!start_thread_with_stack(ThreadKind::Service, std::size_t{1} << 20, [](void* self) { run_writer(*static_cast<Writer*>(self)); }, &w, w.thread)) return;
    }
    wake_writer(w);
}

// before the session ends the slot: a pad that left takes nothing more; one that stays connected (`stop`) gets its motors stopped
void detach_rumble(std::uint32_t slot, bool stop) {
    if (slot < hid::kFirstSlot || slot >= kMaxGamepads) return;
    Writer& w = writer();
    {
        std::lock_guard lock(w.mutex);
        Channel& c = w.channels[slot - hid::kFirstSlot];
        if (c.generation != 0) w.stops[slot - hid::kFirstSlot] = stop ? c.generation : 0;
        w.refusing[slot - hid::kFirstSlot] = false;
        c = Channel{};
    }
    w.wanted[slot - hid::kFirstSlot].store(0, std::memory_order_release);
    wake_writer(w);
}

// the motors of every pad still there stop before the thread ends; no slot's state reaches the next session
void stop_writer() {
    Writer& w = writer();
    if (w.thread.joinable) {
        w.closing.store(true, std::memory_order_release);
        wake_writer(w);
        join_thread(w.thread);
        w.closing.store(false, std::memory_order_release);
    }
    std::lock_guard lock(w.mutex);
    for (std::uint32_t i = 0; i < kHidSlots; ++i) {
        w.channels[i] = Channel{};
        w.stops[i] = 0;
        w.refusing[i] = false;
        w.wanted[i].store(0, std::memory_order_release);
        w.replies[i].store(0, std::memory_order_release);
    }
    w.refusals.store(false, std::memory_order_release);
}

std::uint64_t key_of(HANDLE h) noexcept { return static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(h)); }

std::string narrow(const wchar_t* text, int length) {
    if (length <= 0) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, text, length, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) ::WideCharToMultiByte(CP_UTF8, 0, text, length, out.data(), n, nullptr, nullptr);
    return out;
}

// a report descriptor that states an unsigned field's maximum as a negative number means the field's whole range
void field_range(const HIDP_VALUE_CAPS& c, std::int32_t& minimum, std::int32_t& maximum) noexcept {
    minimum = static_cast<std::int32_t>(c.LogicalMin);
    maximum = static_cast<std::int32_t>(c.LogicalMax);
    if (maximum < minimum && c.BitSize > 0 && c.BitSize < 32) {
        minimum = 0;
        maximum = static_cast<std::int32_t>((std::uint32_t{1} << c.BitSize) - 1u);
    }
}

bool describe(HANDLE handle, Device& device, hid::Descriptor& desc) {
    RID_DEVICE_INFO info{};
    info.cbSize = sizeof info;
    UINT size = sizeof info;
    if (::GetRawInputDeviceInfoW(handle, RIDI_DEVICEINFO, &info, &size) == static_cast<UINT>(-1) || info.dwType != RIM_TYPEHID) return false;
    desc = hid::Descriptor{};
    desc.device = key_of(handle);
    desc.vendor = static_cast<std::uint16_t>(info.hid.dwVendorId);
    desc.product = static_cast<std::uint16_t>(info.hid.dwProductId);
    desc.usage_page = info.hid.usUsagePage;
    desc.usage = info.hid.usUsage;
    if (desc.usage_page != hid::kPageDesktop || (desc.usage != hid::kUsageJoystick && desc.usage != hid::kUsageGamepad)) return false;

    UINT chars = 0;
    (void)::GetRawInputDeviceInfoW(handle, RIDI_DEVICENAME, nullptr, &chars);
    std::wstring path(static_cast<std::size_t>(chars) + 1, L'\0');
    if (chars == 0 || ::GetRawInputDeviceInfoW(handle, RIDI_DEVICENAME, path.data(), &chars) == static_cast<UINT>(-1)) return false;
    const std::string path_utf8 = narrow(path.c_str(), static_cast<int>(::lstrlenW(path.c_str())));
    desc.xinput = hid::path_is_xinput(path_utf8);
    if (desc.xinput) return true;

    UINT bytes = 0;
    (void)::GetRawInputDeviceInfoW(handle, RIDI_PREPARSEDDATA, nullptr, &bytes);
    device.preparsed.assign((static_cast<std::size_t>(bytes) + 7) / 8, 0);
    if (bytes == 0 || ::GetRawInputDeviceInfoW(handle, RIDI_PREPARSEDDATA, device.preparsed.data(), &bytes) == static_cast<UINT>(-1)) return false;
    const auto parsed = static_cast<PHIDP_PREPARSED_DATA>(static_cast<void*>(device.preparsed.data()));
    HIDP_CAPS caps{};
    if (::HidP_GetCaps(parsed, &caps) != HIDP_STATUS_SUCCESS) return false;

    USHORT button_caps = caps.NumberInputButtonCaps;
    std::vector<HIDP_BUTTON_CAPS> buttons(button_caps);
    if (button_caps > 0 && ::HidP_GetButtonCaps(HidP_Input, buttons.data(), &button_caps, parsed) == HIDP_STATUS_SUCCESS) {
        for (USHORT i = 0; i < button_caps; ++i) {
            const HIDP_BUTTON_CAPS& c = buttons[i];
            if (c.UsagePage != hid::kPageButton) continue;
            const auto highest = static_cast<std::uint32_t>(c.IsRange ? c.Range.UsageMax : c.NotRange.Usage);
            desc.button_count = static_cast<std::uint8_t>(std::max<std::uint32_t>(desc.button_count, std::min<std::uint32_t>(highest, hid::kMaxButtons)));
        }
    }
    USHORT value_caps = caps.NumberInputValueCaps;
    std::vector<HIDP_VALUE_CAPS> values(value_caps);
    if (value_caps > 0 && ::HidP_GetValueCaps(HidP_Input, values.data(), &value_caps, parsed) == HIDP_STATUS_SUCCESS) {
        for (USHORT i = 0; i < value_caps; ++i) {
            const HIDP_VALUE_CAPS& c = values[i];
            if (c.UsagePage != hid::kPageDesktop) continue;
            const auto first = static_cast<std::uint32_t>(c.IsRange ? c.Range.UsageMin : c.NotRange.Usage);
            const auto last = static_cast<std::uint32_t>(c.IsRange ? c.Range.UsageMax : c.NotRange.Usage);
            std::int32_t minimum = 0, maximum = 0;
            field_range(c, minimum, maximum);
            for (std::uint32_t usage = first; usage <= last && usage <= hid::kUsageHat; ++usage) {
                if (usage == hid::kUsageHat) {
                    desc.has_hat = true;
                    desc.hat_minimum = minimum;
                    desc.hat_maximum = maximum;
                } else if (hid::add_axis(desc, static_cast<std::uint16_t>(usage), minimum, maximum)) {
                    device.fields[device.field_count++] = AxisField{static_cast<std::uint16_t>(usage), static_cast<std::uint32_t>(c.BitSize), minimum < 0};
                }
            }
        }
    }

    // the name is asked once, on arrival, and only of a device that is a pad
    if (!hid::claims(desc)) return true;
    desc.rumble = hid::rumble_family(desc.vendor, desc.product);
    desc.link = hid::link_of(path_utf8);
    desc.output_length = caps.OutputReportByteLength;
    device.path.assign(path.c_str());
    const HANDLE file = ::CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    wchar_t product[128] = {};
    if (file != INVALID_HANDLE_VALUE) {
        if (!::HidD_GetProductString(file, product, static_cast<ULONG>(sizeof product - sizeof(wchar_t)))) product[0] = L'\0';
        ::CloseHandle(file);
    }
    const std::string name = product[0] != L'\0' ? narrow(product, ::lstrlenW(product)) : std::string("HID gamepad");
    linux_evdev::copy_utf8_name(name, desc.name);
    device.handle = handle;
    return true;
}

Device* device_of(State& s, HANDLE handle) noexcept {
    for (Device& d : s.devices)
        if (d.handle == handle) return &d;
    return nullptr;
}

void arrive(State& s, HANDLE handle) {
    if (device_of(s, handle) != nullptr) return;
    Device device;
    hid::Descriptor desc;
    if (!describe(handle, device, desc)) return;
    if (!s.session.connect(desc, pads::core_sink())) return;
    attach_rumble(s.session.slot_of(desc.device), device.path, desc);
    s.devices.push_back(std::move(device));
}

void arrive_listed(State& s);

void leave(State& s, HANDLE handle) {
    detach_rumble(s.session.slot_of(key_of(handle)), false);
    const bool freed = s.session.disconnect(key_of(handle), pads::core_sink());
    s.devices.erase(std::remove_if(s.devices.begin(), s.devices.end(), [handle](const Device& d) { return d.handle == handle; }), s.devices.end());
    if (freed) arrive_listed(s);  // a pad that found slots 4 to 7 taken has one now
}

// The HID devices the system lists, in the order of their interface paths: the slots of a start do not depend on the system's order.
void arrive_listed(State& s) {
    UINT count = 0;
    if (::GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || count == 0) return;
    std::vector<RAWINPUTDEVICELIST> list(count);
    const UINT listed = ::GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST));
    if (listed == static_cast<UINT>(-1)) return;
    std::vector<std::pair<std::wstring, HANDLE>> found;
    for (UINT i = 0; i < listed; ++i) {
        if (list[i].dwType != RIM_TYPEHID) continue;
        UINT chars = 0;
        (void)::GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICENAME, nullptr, &chars);
        std::wstring path(static_cast<std::size_t>(chars) + 1, L'\0');
        if (chars == 0 || ::GetRawInputDeviceInfoW(list[i].hDevice, RIDI_DEVICENAME, path.data(), &chars) == static_cast<UINT>(-1)) continue;
        path.resize(static_cast<std::size_t>(::lstrlenW(path.c_str())));
        found.emplace_back(std::move(path), list[i].hDevice);
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const auto& entry : found) arrive(s, entry.second);
}

void read_input(State& s, LPARAM lp) {
    JAGE_PROFILE_ZONE("platform.raw_input_report", "platform");
    UINT size = 0;
    const auto input = reinterpret_cast<HRAWINPUT>(lp);
    if (::GetRawInputData(input, RID_INPUT, nullptr, &size, sizeof(RAWINPUTHEADER)) != 0 || size == 0) return;
    if (s.input.size() * 8 < size) s.input.resize((static_cast<std::size_t>(size) + 7) / 8);
    if (::GetRawInputData(input, RID_INPUT, s.input.data(), &size, sizeof(RAWINPUTHEADER)) != size) return;
    const auto* raw = static_cast<const RAWINPUT*>(static_cast<const void*>(s.input.data()));
    constexpr std::size_t kHead = offsetof(RAWINPUT, data.hid.bRawData);
    if (size < kHead || raw->header.dwType != RIM_TYPEHID) return;
    // a report count and size that do not fit what the system handed over are not read
    if (raw->data.hid.dwSizeHid == 0 || static_cast<std::uint64_t>(raw->data.hid.dwSizeHid) * raw->data.hid.dwCount > size - kHead) return;
    Device* device = device_of(s, raw->header.hDevice);
    const std::uint32_t slot = s.session.slot_of(key_of(raw->header.hDevice));
    if (device == nullptr || slot == hid::Session::kNoSlot) return;
    const hid::Descriptor& desc = s.session.slots[slot].desc;
    const auto parsed = static_cast<PHIDP_PREPARSED_DATA>(static_cast<void*>(device->preparsed.data()));
    const ULONG length = raw->data.hid.dwSizeHid;
    for (DWORD r = 0; r < raw->data.hid.dwCount; ++r) {
        const auto report = reinterpret_cast<PCHAR>(const_cast<BYTE*>(raw->data.hid.bRawData)) + static_cast<std::size_t>(r) * length;
        hid::Report out;
        const auto* bytes = reinterpret_cast<const std::uint8_t*>(report);
        if (desc.rumble == hid::RumbleFamily::MirroredHd) {
            if (const std::uint32_t reply = hid::mirrored_reply(bytes, length); reply != 0) {
                writer().replies[slot - hid::kFirstSlot].fetch_or(reply, std::memory_order_acq_rel);
                wake_writer(writer());
                continue;
            }
        }
        if (hid::read_vendor_report(desc, bytes, length, out)) {
            (void)s.session.report(desc.device, out, pads::core_sink());
            continue;
        }
        if (length > 0 && hid::vendor_report_id(desc, bytes[0])) continue;
        USAGE down[128];
        ULONG count = static_cast<ULONG>(std::size(down));
        out.has_buttons = ::HidP_GetUsages(HidP_Input, hid::kPageButton, 0, down, &count, parsed, report, length) == HIDP_STATUS_SUCCESS;
        if (out.has_buttons) {
            for (ULONG i = 0; i < count; ++i)
                if (down[i] >= 1 && down[i] <= hid::kMaxButtons) out.buttons |= std::uint64_t{1} << (static_cast<std::uint32_t>(down[i]) - 1u);
        }
        out.axis_mask = 0;
        for (std::uint32_t i = 0; i < desc.axis_count; ++i) {
            ULONG value = 0;
            if (::HidP_GetUsageValue(HidP_Input, hid::kPageDesktop, 0, desc.axes[i].usage, &value, parsed, report, length) != HIDP_STATUS_SUCCESS) continue;
            const AxisField* field = nullptr;
            for (std::uint32_t f = 0; f < device->field_count; ++f)
                if (device->fields[f].usage == desc.axes[i].usage) field = &device->fields[f];
            out.axis_mask |= 1u << i;
            out.axes[i] = field != nullptr && field->is_signed ? hid::sign_extend(static_cast<std::uint32_t>(value), field->bits) : static_cast<std::int32_t>(value);
        }
        ULONG hat = 0;
        if (desc.has_hat && ::HidP_GetUsageValue(HidP_Input, hid::kPageDesktop, 0, hid::kUsageHat, &hat, parsed, report, length) == HIDP_STATUS_SUCCESS) {
            out.has_hat = true;
            out.hat = static_cast<std::int32_t>(hat);
        }
        (void)s.session.report(desc.device, out, pads::core_sink());
    }
}

LRESULT CALLBACK hid_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    State& s = state();
    if (msg == WM_INPUT_DEVICE_CHANGE) {
        const auto handle = reinterpret_cast<HANDLE>(lp);
        if (wp == GIDC_ARRIVAL) arrive(s, handle);
        else if (wp == GIDC_REMOVAL) leave(s, handle);
        return 0;
    }
    if (msg == WM_INPUT) read_input(s, lp);
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

void start(State& s) {
    s.started = true;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof wc;
    wc.lpfnWndProc = &hid_proc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    (void)::RegisterClassExW(&wc);  // registered already after a shutdown
    s.window = ::CreateWindowExW(0, kClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
    if (s.window == nullptr) return;
    RAWINPUTDEVICE kinds[2] = {};
    kinds[0].usUsagePage = kinds[1].usUsagePage = hid::kPageDesktop;
    kinds[0].usUsage = hid::kUsageJoystick;
    kinds[1].usUsage = hid::kUsageGamepad;
    kinds[0].dwFlags = kinds[1].dwFlags = RIDEV_INPUTSINK | RIDEV_DEVNOTIFY;
    kinds[0].hwndTarget = kinds[1].hwndTarget = s.window;
    if (!::RegisterRawInputDevices(kinds, 2, sizeof(RAWINPUTDEVICE))) return;
    arrive_listed(s);
}

// the slots whose pad refused rumble say so with the info of the pad there now
void publish_refusals(State& s) {
    Writer& w = writer();
    if (!w.refusals.exchange(false, std::memory_order_acq_rel)) return;
    std::lock_guard lock(w.mutex);
    for (std::uint32_t i = 0; i < kHidSlots; ++i) {
        const hid::Session::Slot& slot = s.session.slots[hid::kFirstSlot + i];
        if (!w.refusing[i] || !slot.occupied) continue;
        GamepadInfo info = hid::make_info(slot.desc);
        info.rumble = false;
        backend::set_gamepad_info(hid::kFirstSlot + i, info);
    }
}

}  // namespace

void win32_poll_hid_gamepads() {
    JAGE_PROFILE_ZONE("platform.raw_input_pads_poll", "platform");
    State& s = state();
    if (!s.started) start(s);
    if (const std::uint64_t g = controller_map::generation(); g != s.generation) {
        s.generation = g;
        s.session.remap(pads::core_sink());
        for (std::uint32_t i = hid::kFirstSlot; i < kMaxGamepads; ++i)
            if (!s.session.slots[i].occupied) detach_rumble(i, true);
        writer().refusals.store(true, std::memory_order_release);
        s.devices.erase(std::remove_if(s.devices.begin(), s.devices.end(), [&s](const Device& d) { return s.session.slot_of(key_of(d.handle)) == hid::Session::kNoSlot; }), s.devices.end());
        // a new row may claim a device that was a joystick
        arrive_listed(s);
        win32_joysticks_changed();
    }
    publish_refusals(s);
}

std::size_t win32_gamepad_ids(std::span<joystick::UsbId> out) {
    UINT count = 0;
    if (::GetRawInputDeviceList(nullptr, &count, sizeof(RAWINPUTDEVICELIST)) != 0 || count == 0) return 0;
    std::vector<RAWINPUTDEVICELIST> list(count);
    const UINT listed = ::GetRawInputDeviceList(list.data(), &count, sizeof(RAWINPUTDEVICELIST));
    if (listed == static_cast<UINT>(-1)) return 0;
    std::size_t found = 0;
    for (UINT i = 0; i < listed && found < out.size(); ++i) {
        if (list[i].dwType != RIM_TYPEHID) continue;
        Device device;
        hid::Descriptor desc;
        if (describe(list[i].hDevice, device, desc) && (desc.xinput || hid::claims(desc))) out[found++] = joystick::UsbId{desc.vendor, desc.product};
    }
    return found;
}

void win32_set_hid_rumble(std::uint32_t slot, float low, float high) noexcept {
    if (slot < hid::kFirstSlot || slot >= kMaxGamepads) return;
    Writer& w = writer();
    w.wanted[slot - hid::kFirstSlot].store(pack({hid::amplitude(low), hid::amplitude(high)}), std::memory_order_release);
    wake_writer(w);
}

void win32_shutdown_hid_gamepads() noexcept {
    State& s = state();
    if (!s.started) return;
    if (s.window != nullptr) {
        RAWINPUTDEVICE kinds[2] = {};
        kinds[0].usUsagePage = kinds[1].usUsagePage = hid::kPageDesktop;
        kinds[0].usUsage = hid::kUsageJoystick;
        kinds[1].usUsage = hid::kUsageGamepad;
        kinds[0].dwFlags = kinds[1].dwFlags = RIDEV_REMOVE;
        (void)::RegisterRawInputDevices(kinds, 2, sizeof(RAWINPUTDEVICE));
        if (::GetWindowThreadProcessId(s.window, nullptr) == ::GetCurrentThreadId()) ::DestroyWindow(s.window);
        else ::PostMessageW(s.window, WM_CLOSE, 0, 0);
        s.window = nullptr;
    }
    stop_writer();
    s.session.shutdown(pads::core_sink());
    s.devices.clear();
    s.started = false;
}

}  // namespace jage::platform
