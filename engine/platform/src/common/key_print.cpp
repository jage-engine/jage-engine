#include <array>
#include <cstddef>
#include <mutex>
#include <string>

#include "jage/platform/backend.hpp"
#include "jage/platform/window.hpp"

namespace jage::platform {
namespace {

using KeyTable = std::array<Key, static_cast<std::size_t>(Key::Count)>;

constexpr bool prints(Key k) noexcept { return (k >= Key::Apostrophe && k <= Key::Z) || (k >= Key::LeftBracket && k <= Key::GraveAccent); }
constexpr bool letter_or_digit(Key k) noexcept { return (k >= Key::A && k <= Key::Z) || (k >= Key::D0 && k <= Key::D9); }
template <typename F> void each_printing_key(F&& f) {
    for (std::size_t i = 0; i < static_cast<std::size_t>(Key::Count); ++i) if (prints(static_cast<Key>(i))) f(static_cast<Key>(i));
}

KeyTable read_layout() {
    KeyTable out{};
    std::array<bool, static_cast<std::size_t>(Key::Count)> printed{};
    each_printing_key([&](Key place) {
        const std::string label = key_label(place);
        each_printing_key([&](Key k) { if (backend::english_key_label(k) == label) { out[static_cast<std::size_t>(place)] = k; printed[static_cast<std::size_t>(k)] = true; } });
    });
    // a letter or digit no key prints (Cyrillic, the French digits) stays on its place, as a sign on a key with a foreign label does
    each_printing_key([&](Key place) {
        Key& k = out[static_cast<std::size_t>(place)];
        if (k == Key::Unknown || (letter_or_digit(place) && !printed[static_cast<std::size_t>(place)])) k = place;
    });
    return out;
}

}  // namespace

Key printed_key(Key place) {
    if (!prints(place)) return place;
    static std::mutex mutex;
    static std::string layout;
    static KeyTable table{};
    const std::string now = keyboard_layout();
    const std::lock_guard lock(mutex);
    if (now != layout || table[static_cast<std::size_t>(Key::A)] == Key::Unknown) {
        table = read_layout();
        layout = now;
    }
    return table[static_cast<std::size_t>(place)];
}

std::string shortcut_key_label(Key k) {
    if (!prints(k) || letter_or_digit(k)) return backend::english_key_label(k);
    const std::string english = backend::english_key_label(k);
    bool shown = false;
    each_printing_key([&](Key place) { shown = shown || (printed_key(place) == k && key_label(place) == english); });
    return shown || printed_key(k) != k ? english : key_label(k);
}

}  // namespace jage::platform
