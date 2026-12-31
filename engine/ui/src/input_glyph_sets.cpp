#include "jage/ui/input_glyphs.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <mutex>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/backend.hpp"

namespace jage::ui {
namespace {

constexpr std::size_t kKeyCount = static_cast<std::size_t>(platform::Key::Count);
constexpr std::size_t kMouseCount = 10;
constexpr std::size_t kPadCount = 34;
constexpr std::size_t kTouchCount = 3;
constexpr std::size_t kNativeSlots = 64;

constexpr GlyphDef make_def(GlyphForm form, GlyphSymbol sym, const char* lbl) noexcept {
    GlyphDef d{};
    d.form = form;
    d.symbol = sym;
    if (lbl != nullptr) {
        for (std::size_t i = 0; i + 1 < sizeof(d.label) && lbl[i] != '\0'; ++i) d.label[i] = lbl[i];
    }
    return d;
}

constexpr std::array<std::string_view, kKeyCount> kKeyNames = {
    "",
    "key/space", "key/quote", "key/comma", "key/minus", "key/period", "key/slash",
    "key/0", "key/1", "key/2", "key/3", "key/4", "key/5", "key/6", "key/7", "key/8", "key/9",
    "key/semicolon", "key/equals",
    "key/a", "key/b", "key/c", "key/d", "key/e", "key/f", "key/g", "key/h", "key/i", "key/j",
    "key/k", "key/l", "key/m", "key/n", "key/o", "key/p", "key/q", "key/r", "key/s", "key/t",
    "key/u", "key/v", "key/w", "key/x", "key/y", "key/z",
    "key/left-bracket", "key/backslash", "key/right-bracket", "key/backquote",
    "key/escape", "key/enter", "key/tab", "key/backspace", "key/insert", "key/delete",
    "key/right", "key/left", "key/down", "key/up", "key/page-up", "key/page-down", "key/home", "key/end",
    "key/caps-lock", "key/scroll-lock", "key/num-lock", "key/print-screen", "key/pause",
    "key/f1", "key/f2", "key/f3", "key/f4", "key/f5", "key/f6", "key/f7", "key/f8", "key/f9", "key/f10",
    "key/f11", "key/f12", "key/f13", "key/f14", "key/f15", "key/f16", "key/f17", "key/f18", "key/f19", "key/f20",
    "key/numpad-0", "key/numpad-1", "key/numpad-2", "key/numpad-3", "key/numpad-4",
    "key/numpad-5", "key/numpad-6", "key/numpad-7", "key/numpad-8", "key/numpad-9",
    "key/numpad-period", "key/numpad-divide", "key/numpad-multiply", "key/numpad-minus",
    "key/numpad-plus", "key/numpad-enter", "key/numpad-equals",
    "key/left-shift", "key/left-ctrl", "key/left-alt", "key/left-super",
    "key/right-shift", "key/right-ctrl", "key/right-alt", "key/right-super", "key/menu"
};
static_assert(kKeyNames.size() == static_cast<std::size_t>(platform::Key::Count));

constexpr std::array<std::string_view, kMouseCount> kMouseNames = {
    "mouse/left", "mouse/right", "mouse/middle", "mouse/back", "mouse/forward",
    "mouse/move", "mouse/move-x", "mouse/move-y", "mouse/wheel", "mouse/wheel-x"
};

constexpr std::array<std::string_view, kMouseCount> kMouseTexts = {
    "Left Mouse", "Right Mouse", "Middle Mouse", "Mouse Back", "Mouse Forward",
    "Mouse Move", "Mouse X", "Mouse Y", "Mouse Wheel", "Mouse Wheel X"
};

constexpr std::array<GlyphDef, kMouseCount> kMouseDefs = {
    make_def(GlyphForm::MouseButton, GlyphSymbol::Left, "LMB"),
    make_def(GlyphForm::MouseButton, GlyphSymbol::Right, "RMB"),
    make_def(GlyphForm::MouseButton, GlyphSymbol::Middle, "MMB"),
    make_def(GlyphForm::MouseButton, GlyphSymbol::Lit0, "M4"),
    make_def(GlyphForm::MouseButton, GlyphSymbol::Lit1, "M5"),
    make_def(GlyphForm::Mouse, GlyphSymbol::None, "Move"),
    make_def(GlyphForm::Mouse, GlyphSymbol::ArrowsX, "MX"),
    make_def(GlyphForm::Mouse, GlyphSymbol::ArrowsY, "MY"),
    make_def(GlyphForm::MouseWheel, GlyphSymbol::ArrowsY, "Wheel"),
    make_def(GlyphForm::MouseWheel, GlyphSymbol::ArrowsX, "Wheel X")
};

constexpr std::array<std::string_view, kPadCount> kPadNames = {
    "pad/south", "pad/east", "pad/west", "pad/north",
    "pad/left-shoulder", "pad/right-shoulder", "pad/back", "pad/start", "pad/guide",
    "pad/left-stick-press", "pad/right-stick-press",
    "pad/dpad/up", "pad/dpad/right", "pad/dpad/down", "pad/dpad/left",
    "pad/dpad", "pad/dpad/x", "pad/dpad/y",
    "pad/left-trigger", "pad/right-trigger",
    "pad/left-stick", "pad/left-stick/x", "pad/left-stick/y",
    "pad/left-stick/up", "pad/left-stick/down", "pad/left-stick/left", "pad/left-stick/right",
    "pad/right-stick", "pad/right-stick/x", "pad/right-stick/y",
    "pad/right-stick/up", "pad/right-stick/down", "pad/right-stick/left", "pad/right-stick/right"
};

constexpr std::array<GlyphDef, kPadCount> kLettersDefs = {
    make_def(GlyphForm::Round, GlyphSymbol::None, "A"),
    make_def(GlyphForm::Round, GlyphSymbol::None, "B"),
    make_def(GlyphForm::Round, GlyphSymbol::None, "X"),
    make_def(GlyphForm::Round, GlyphSymbol::None, "Y"),
    make_def(GlyphForm::Bumper, GlyphSymbol::None, "LB"),
    make_def(GlyphForm::Bumper, GlyphSymbol::None, "RB"),
    make_def(GlyphForm::Centre, GlyphSymbol::Left, "Back"),
    make_def(GlyphForm::Centre, GlyphSymbol::Right, "Start"),
    make_def(GlyphForm::Centre, GlyphSymbol::Middle, "Guide"),
    make_def(GlyphForm::StickPress, GlyphSymbol::None, "LS"),
    make_def(GlyphForm::StickPress, GlyphSymbol::None, "RS"),
    make_def(GlyphForm::DpadArm, GlyphSymbol::ArrowUp, "Up"),
    make_def(GlyphForm::DpadArm, GlyphSymbol::ArrowRight, "Right"),
    make_def(GlyphForm::DpadArm, GlyphSymbol::ArrowDown, "Down"),
    make_def(GlyphForm::DpadArm, GlyphSymbol::ArrowLeft, "Left"),
    make_def(GlyphForm::Dpad, GlyphSymbol::None, "D-Pad"),
    make_def(GlyphForm::DpadAxis, GlyphSymbol::ArrowsX, "D-X"),
    make_def(GlyphForm::DpadAxis, GlyphSymbol::ArrowsY, "D-Y"),
    make_def(GlyphForm::Trigger, GlyphSymbol::None, "LT"),
    make_def(GlyphForm::Trigger, GlyphSymbol::None, "RT"),
    make_def(GlyphForm::Stick, GlyphSymbol::None, "L"),
    make_def(GlyphForm::StickAxis, GlyphSymbol::ArrowsX, "L"),
    make_def(GlyphForm::StickAxis, GlyphSymbol::ArrowsY, "L"),
    make_def(GlyphForm::StickDirection, GlyphSymbol::ArrowUp, "L"),
    make_def(GlyphForm::StickDirection, GlyphSymbol::ArrowDown, "L"),
    make_def(GlyphForm::StickDirection, GlyphSymbol::ArrowLeft, "L"),
    make_def(GlyphForm::StickDirection, GlyphSymbol::ArrowRight, "L"),
    make_def(GlyphForm::Stick, GlyphSymbol::None, "R"),
    make_def(GlyphForm::StickAxis, GlyphSymbol::ArrowsX, "R"),
    make_def(GlyphForm::StickAxis, GlyphSymbol::ArrowsY, "R"),
    make_def(GlyphForm::StickDirection, GlyphSymbol::ArrowUp, "R"),
    make_def(GlyphForm::StickDirection, GlyphSymbol::ArrowDown, "R"),
    make_def(GlyphForm::StickDirection, GlyphSymbol::ArrowLeft, "R"),
    make_def(GlyphForm::StickDirection, GlyphSymbol::ArrowRight, "R")
};

constexpr std::array<std::string_view, kPadCount> kLettersTexts = {
    "A", "B", "X", "Y",
    "LB", "RB", "Select", "Start", "Guide",
    "LS", "RS",
    "D-Pad Up", "D-Pad Right", "D-Pad Down", "D-Pad Left",
    "D-Pad", "D-Pad X", "D-Pad Y",
    "LT", "RT",
    "LS", "LS x", "LS y", "LS up", "LS down", "LS left", "LS right",
    "RS", "RS x", "RS y", "RS up", "RS down", "RS left", "RS right"
};

constexpr std::array<std::string_view, kTouchCount> kTouchNames = {
    "touch/tap", "touch/hold", "touch/drag"
};

constexpr std::array<std::string_view, kTouchCount> kTouchTexts = {
    "Tap", "Hold", "Drag"
};

constexpr GlyphDef kEmptyDef{};
constexpr GlyphSet kSetEmpty(GlyphSet::Kind::Empty, "");
constexpr GlyphSet kSetKeyboardMouse(GlyphSet::Kind::KeyboardMouse, "keyboard-mouse");
constexpr GlyphSet kSetLetters(GlyphSet::Kind::Letters, "letters");
constexpr std::array<std::string_view, 2> kBuiltinNames = {"keyboard-mouse", "letters"};

bool is_wide_key(platform::Key k) noexcept {
    switch (k) {
        case platform::Key::Space:
        case platform::Key::Enter:
        case platform::Key::Tab:
        case platform::Key::Backspace:
        case platform::Key::CapsLock:
        case platform::Key::LeftShift:
        case platform::Key::RightShift:
        case platform::Key::LeftControl:
        case platform::Key::RightControl:
        case platform::Key::LeftAlt:
        case platform::Key::RightAlt:
        case platform::Key::LeftSuper:
        case platform::Key::RightSuper:
        case platform::Key::Escape:
        case platform::Key::Delete:
        case platform::Key::Insert:
        case platform::Key::KpEnter:
            return true;
        default:
            return false;
    }
}

GlyphSymbol key_symbol(platform::Key k) noexcept {
    switch (k) {
        case platform::Key::Up: return GlyphSymbol::ArrowUp;
        case platform::Key::Right: return GlyphSymbol::ArrowRight;
        case platform::Key::Down: return GlyphSymbol::ArrowDown;
        case platform::Key::Left: return GlyphSymbol::ArrowLeft;
        default: return GlyphSymbol::None;
    }
}

void copy_utf8_trunc(char* dst, std::size_t cap, std::string_view src) noexcept {
    if (cap == 0) return;
    std::size_t n = std::min(src.size(), cap - 1);
    while (n > 0 && n < src.size() && (static_cast<unsigned char>(src[n]) & 0xC0u) == 0x80u) --n;
    if (n > 0) std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

struct KeyLabelCache {
    std::mutex mutex;
    bool filled = false;
    KeyLabelProvider provider = nullptr;
    std::uint64_t checked_epoch = ~std::uint64_t{0};
    std::uint64_t provider_rev = 0;
    std::uint64_t filled_provider_rev = ~std::uint64_t{0};
    std::atomic<std::uint64_t> label_epoch{0};
    std::string filled_layout;
    std::array<GlyphDef, kKeyCount> defs{};
    std::array<std::string, kKeyCount> texts{};
};

KeyLabelCache& key_cache() {
    static KeyLabelCache c;
    return c;
}

void fill_key_cache_locked(KeyLabelCache& c) {
    c.defs[0] = kEmptyDef;
    c.texts[0].clear();
    for (std::size_t i = 1; i < kKeyCount; ++i) {
        const auto k = static_cast<platform::Key>(i);
        std::string lbl = c.provider != nullptr ? c.provider(k) : platform::key_label(k);
        if (lbl.empty()) lbl = platform::backend::english_key_label(k);
        c.texts[i] = lbl;
        const GlyphSymbol sym = key_symbol(k);
        std::string_view cap_lbl = lbl;
        if (k == platform::Key::LeftShift || k == platform::Key::RightShift) cap_lbl = "Shift";
        else if (k == platform::Key::LeftControl || k == platform::Key::RightControl) cap_lbl = "Ctrl";
        else if (k == platform::Key::LeftAlt || k == platform::Key::RightAlt) cap_lbl = "Alt";
        else if (k == platform::Key::LeftSuper || k == platform::Key::RightSuper) cap_lbl = "Sys";
        else if (k == platform::Key::Backspace) cap_lbl = "Bksp";
        else if (k == platform::Key::CapsLock) cap_lbl = "Caps";
        else if (k == platform::Key::Escape) cap_lbl = "Esc";
        else if (k == platform::Key::Delete) cap_lbl = "Del";
        else if (k == platform::Key::Insert) cap_lbl = "Ins";
        else if (k == platform::Key::PageUp) cap_lbl = "PgUp";
        else if (k == platform::Key::PageDown) cap_lbl = "PgDn";
        else if (k == platform::Key::PrintScreen) cap_lbl = "PrtSc";
        else if (k == platform::Key::ScrollLock) cap_lbl = "ScrLk";
        else if (k == platform::Key::NumLock) cap_lbl = "NumLk";
        else if (k == platform::Key::Menu) cap_lbl = "Menu";
        GlyphDef d{};
        d.form = is_wide_key(k) || cap_lbl.size() >= 3 ? GlyphForm::KeyCapWide : GlyphForm::KeyCap;
        d.symbol = sym;
        if (sym == GlyphSymbol::None) copy_utf8_trunc(d.label, sizeof(d.label), cap_lbl);
        c.defs[i] = d;
    }
    c.filled = true;
    c.label_epoch.fetch_add(1, std::memory_order_release);
}

void ensure_key_cache(bool check_layout_always = false) {
    KeyLabelCache& c = key_cache();
    const std::uint64_t ep = platform::device_epoch();
    std::lock_guard lock(c.mutex);
    if (c.filled && c.filled_provider_rev == c.provider_rev && !check_layout_always && c.checked_epoch == ep) return;
    std::string cur_layout = platform::keyboard_layout();
    if (!c.filled || c.filled_provider_rev != c.provider_rev || cur_layout != c.filled_layout) {
        c.filled_layout = std::move(cur_layout);
        c.filled_provider_rev = c.provider_rev;
        fill_key_cache_locked(c);
    }
    c.checked_epoch = ep;
}

struct NativeKeyTable {
    std::mutex mutex;
    std::uint32_t codes[kNativeSlots] = {};
    char names[kNativeSlots][32] = {};
    char texts[kNativeSlots][24] = {};
    GlyphDef defs[kNativeSlots] = {};
    std::size_t count = 0;
    bool overflow_warned = false;
};

NativeKeyTable& native_keys() {
    static NativeKeyTable t;
    return t;
}

struct Registry {
    std::mutex mutex;
    struct Entry {
        platform::DeviceClass cls = platform::DeviceClass::None;
        std::uint8_t variant = 0;
        std::shared_ptr<const GlyphSet> set;
    };
    std::vector<Entry> overrides;
    std::atomic<std::uint64_t> epoch{0};
};

Registry& registry() {
    static Registry r;
    return r;
}

}  // namespace

std::string_view glyph_name(GlyphId id) noexcept {
    const auto v = static_cast<std::uint16_t>(id);
    if (v >= 1 && v < kKeyCount) return kKeyNames[v];
    if (v >= static_cast<std::uint16_t>(GlyphId::MouseLeft) && v < static_cast<std::uint16_t>(GlyphId::MouseLeft) + kMouseCount)
        return kMouseNames[v - static_cast<std::uint16_t>(GlyphId::MouseLeft)];
    if (v >= static_cast<std::uint16_t>(GlyphId::PadSouth) && v < static_cast<std::uint16_t>(GlyphId::PadSouth) + kPadCount)
        return kPadNames[v - static_cast<std::uint16_t>(GlyphId::PadSouth)];
    if (v >= static_cast<std::uint16_t>(GlyphId::TouchTap) && v < static_cast<std::uint16_t>(GlyphId::TouchTap) + kTouchCount)
        return kTouchNames[v - static_cast<std::uint16_t>(GlyphId::TouchTap)];
    if (v >= static_cast<std::uint16_t>(GlyphId::NativeKeyFirst) && v < static_cast<std::uint16_t>(GlyphId::Count)) {
        const std::size_t slot = v - static_cast<std::uint16_t>(GlyphId::NativeKeyFirst);
        NativeKeyTable& t = native_keys();
        std::lock_guard lock(t.mutex);
        if (slot < t.count) return t.names[slot];
    }
    return {};
}

GlyphId native_key_glyph(std::uint32_t code) noexcept {
    if (code == 0) return GlyphId::None;
    NativeKeyTable& t = native_keys();
    std::lock_guard lock(t.mutex);
    for (std::size_t i = 0; i < t.count; ++i)
        if (t.codes[i] == code) return static_cast<GlyphId>(static_cast<std::uint16_t>(GlyphId::NativeKeyFirst) + i);
    if (t.count >= kNativeSlots) {
        if (!t.overflow_warned) {
            t.overflow_warned = true;
            core::emit(core::Severity::Warning, "ui", "native_key_glyph: all 64 native key glyph slots are taken");
        }
        return GlyphId::None;
    }
    const std::size_t slot = t.count++;
    t.codes[slot] = code;
    std::snprintf(t.names[slot], sizeof(t.names[slot]), "key/native/%u", code);
    std::snprintf(t.texts[slot], sizeof(t.texts[slot]), "Key %u", code);
    t.defs[slot] = make_def(GlyphForm::KeyCapWide, GlyphSymbol::None, t.texts[slot]);
    return static_cast<GlyphId>(static_cast<std::uint16_t>(GlyphId::NativeKeyFirst) + slot);
}

GlyphId glyph_named(std::string_view name) noexcept {
    if (name.empty()) return GlyphId::None;
    if (name.starts_with("key/native/")) {
        const std::string_view tail = name.substr(11);
        std::uint32_t code = 0;
        const auto [ptr, ec] = std::from_chars(tail.data(), tail.data() + tail.size(), code);
        if (ec == std::errc{} && ptr == tail.data() + tail.size() && code != 0) return native_key_glyph(code);
        return GlyphId::None;
    }
    if (name.starts_with("key/")) {
        for (std::size_t i = 1; i < kKeyCount; ++i)
            if (kKeyNames[i] == name) return static_cast<GlyphId>(i);
        return GlyphId::None;
    }
    if (name.starts_with("mouse/")) {
        for (std::size_t i = 0; i < kMouseCount; ++i)
            if (kMouseNames[i] == name) return static_cast<GlyphId>(static_cast<std::uint16_t>(GlyphId::MouseLeft) + i);
        return GlyphId::None;
    }
    if (name.starts_with("pad/")) {
        for (std::size_t i = 0; i < kPadCount; ++i)
            if (kPadNames[i] == name) return static_cast<GlyphId>(static_cast<std::uint16_t>(GlyphId::PadSouth) + i);
        return GlyphId::None;
    }
    if (name.starts_with("touch/")) {
        for (std::size_t i = 0; i < kTouchCount; ++i)
            if (kTouchNames[i] == name) return static_cast<GlyphId>(static_cast<std::uint16_t>(GlyphId::TouchTap) + i);
        return GlyphId::None;
    }
    return GlyphId::None;
}

bool GlyphSet::has(GlyphId id) const noexcept {
    const auto v = static_cast<std::uint16_t>(id);
    if (kind_ == Kind::KeyboardMouse) {
        if (v >= 1 && v < kKeyCount) return true;
        if (v >= static_cast<std::uint16_t>(GlyphId::MouseLeft) && v < static_cast<std::uint16_t>(GlyphId::MouseLeft) + kMouseCount) return true;
        if (v >= static_cast<std::uint16_t>(GlyphId::NativeKeyFirst) && v < static_cast<std::uint16_t>(GlyphId::Count)) {
            NativeKeyTable& t = native_keys();
            std::lock_guard lock(t.mutex);
            return static_cast<std::size_t>(v - static_cast<std::uint16_t>(GlyphId::NativeKeyFirst)) < t.count;
        }
        return false;
    }
    if (kind_ == Kind::Letters) {
        return v >= static_cast<std::uint16_t>(GlyphId::PadSouth) && v < static_cast<std::uint16_t>(GlyphId::PadSouth) + kPadCount;
    }
    return false;
}

const GlyphDef& GlyphSet::def(GlyphId id) const noexcept {
    const auto v = static_cast<std::uint16_t>(id);
    if (kind_ == Kind::KeyboardMouse) {
        if (v >= 1 && v < kKeyCount) {
            ensure_key_cache();
            return key_cache().defs[v];
        }
        if (v >= static_cast<std::uint16_t>(GlyphId::MouseLeft) && v < static_cast<std::uint16_t>(GlyphId::MouseLeft) + kMouseCount)
            return kMouseDefs[v - static_cast<std::uint16_t>(GlyphId::MouseLeft)];
        if (v >= static_cast<std::uint16_t>(GlyphId::NativeKeyFirst) && v < static_cast<std::uint16_t>(GlyphId::Count)) {
            const std::size_t slot = v - static_cast<std::uint16_t>(GlyphId::NativeKeyFirst);
            NativeKeyTable& t = native_keys();
            std::lock_guard lock(t.mutex);
            if (slot < t.count) return t.defs[slot];
        }
    } else if (kind_ == Kind::Letters) {
        if (v >= static_cast<std::uint16_t>(GlyphId::PadSouth) && v < static_cast<std::uint16_t>(GlyphId::PadSouth) + kPadCount)
            return kLettersDefs[v - static_cast<std::uint16_t>(GlyphId::PadSouth)];
    }
    return kEmptyDef;
}

std::string_view GlyphSet::text(GlyphId id) const noexcept {
    const auto v = static_cast<std::uint16_t>(id);
    if (v >= 1 && v < kKeyCount) {
        ensure_key_cache(true);
        return key_cache().texts[v];
    }
    if (v >= static_cast<std::uint16_t>(GlyphId::MouseLeft) && v < static_cast<std::uint16_t>(GlyphId::MouseLeft) + kMouseCount)
        return kMouseTexts[v - static_cast<std::uint16_t>(GlyphId::MouseLeft)];
    if (v >= static_cast<std::uint16_t>(GlyphId::PadSouth) && v < static_cast<std::uint16_t>(GlyphId::PadSouth) + kPadCount)
        return kLettersTexts[v - static_cast<std::uint16_t>(GlyphId::PadSouth)];
    if (v >= static_cast<std::uint16_t>(GlyphId::TouchTap) && v < static_cast<std::uint16_t>(GlyphId::TouchTap) + kTouchCount)
        return kTouchTexts[v - static_cast<std::uint16_t>(GlyphId::TouchTap)];
    if (v >= static_cast<std::uint16_t>(GlyphId::NativeKeyFirst) && v < static_cast<std::uint16_t>(GlyphId::Count)) {
        const std::size_t slot = v - static_cast<std::uint16_t>(GlyphId::NativeKeyFirst);
        NativeKeyTable& t = native_keys();
        std::lock_guard lock(t.mutex);
        if (slot < t.count) return t.texts[slot];
    }
    return {};
}

float GlyphSet::aspect(GlyphId id) const noexcept {
    const GlyphDef& d = def(id);
    switch (d.form) {
        case GlyphForm::KeyCapWide: return 1.75f;
        case GlyphForm::KeyCapTall: return 0.78f;
        case GlyphForm::Bumper: return 1.5f;
        case GlyphForm::Pill: return 1.6f;
        case GlyphForm::Centre: return 1.35f;
        case GlyphForm::Mouse:
        case GlyphForm::MouseButton:
        case GlyphForm::MouseWheel: return 0.78f;
        case GlyphForm::Text: {
            const std::string_view t = text(id);
            return std::max(1.0f, static_cast<float>(t.size()) * 0.55f + 0.4f);
        }
        default: return 1.0f;
    }
}

const GlyphSet& builtin_glyph_set(std::string_view name) noexcept {
    if (name == "keyboard-mouse") return kSetKeyboardMouse;
    if (name == "letters") return kSetLetters;
    return kSetEmpty;
}

std::span<const std::string_view> builtin_glyph_sets() noexcept { return kBuiltinNames; }

void use_glyph_set(platform::DeviceClass cls, std::uint8_t variant, std::shared_ptr<const GlyphSet> set) {
    Registry& r = registry();
    std::lock_guard lock(r.mutex);
    for (auto it = r.overrides.begin(); it != r.overrides.end(); ++it) {
        if (it->cls == cls && it->variant == variant) {
            if (!set) r.overrides.erase(it);
            else it->set = std::move(set);
            r.epoch.fetch_add(1, std::memory_order_release);
            return;
        }
    }
    if (set) r.overrides.push_back(Registry::Entry{cls, variant, std::move(set)});
    r.epoch.fetch_add(1, std::memory_order_release);
}

const GlyphSet& glyph_set(platform::DeviceClass cls, std::uint8_t variant) noexcept {
    Registry& r = registry();
    {
        std::lock_guard lock(r.mutex);
        for (const Registry::Entry& e : r.overrides) {
            if (e.cls == cls && e.variant == variant && e.set) return *e.set;
        }
        if (variant != 0) {
            for (const Registry::Entry& e : r.overrides) {
                if (e.cls == cls && e.variant == 0 && e.set) return *e.set;
            }
        }
    }
    switch (cls) {
        case platform::DeviceClass::KeyboardMouse:
            return kSetKeyboardMouse;
        case platform::DeviceClass::GamepadLetters:
        case platform::DeviceClass::GamepadGeneric:
        case platform::DeviceClass::Handheld:
        case platform::DeviceClass::GamepadShapes:
        case platform::DeviceClass::GamepadLettersMirrored:
        case platform::DeviceClass::PlatformOwn:
            return kSetLetters;
        case platform::DeviceClass::Touch:
        case platform::DeviceClass::None:
        default:
            return kSetEmpty;
    }
}

std::uint64_t glyph_set_epoch() noexcept {
    return registry().epoch.load(std::memory_order_acquire);
}

std::uint64_t key_label_epoch() noexcept {
    return key_cache().label_epoch.load(std::memory_order_acquire);
}

void reset_glyph_sets() noexcept {
    Registry& r = registry();
    std::lock_guard lock(r.mutex);
    if (!r.overrides.empty()) {
        r.overrides.clear();
        r.epoch.fetch_add(1, std::memory_order_release);
    }
}

void prepare_key_labels() noexcept {
    ensure_key_cache();
}

void refresh_key_labels() noexcept {
    KeyLabelCache& c = key_cache();
    std::lock_guard lock(c.mutex);
    c.filled_layout = platform::keyboard_layout();
    c.filled_provider_rev = c.provider_rev;
    c.checked_epoch = platform::device_epoch();
    fill_key_cache_locked(c);
}

void set_key_label_provider(KeyLabelProvider provider) noexcept {
    KeyLabelCache& c = key_cache();
    {
        std::lock_guard lock(c.mutex);
        c.provider = provider;
        ++c.provider_rev;
        c.filled = false;
        c.label_epoch.fetch_add(1, std::memory_order_release);
    }
    registry().epoch.fetch_add(1, std::memory_order_release);
}

}  // namespace jage::ui
