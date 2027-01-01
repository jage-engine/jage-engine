// The tablets that sent something (pen.hpp).
#include <cstdio>
#include <mutex>

#include "jage/platform/pen.hpp"

namespace jage::platform {
namespace {
struct Tablets { std::mutex mutex; std::vector<PenTablet> all; };
Tablets& tablets() { static Tablets t; return t; }
}  // namespace

std::uint32_t pen_tablet(std::string_view key, std::string_view name) {
    if (key.empty() || key == kPenWithoutTablet) return 0;
    Tablets& t = tablets();
    const std::lock_guard lock(t.mutex);
    for (const PenTablet& known : t.all) if (known.key == key) return known.id;
    const auto id = static_cast<std::uint32_t>(t.all.size() + 1);
    t.all.push_back({id, std::string(key), std::string(name.empty() ? key : name)});
    return id;
}

PenTablet pen_tablet(std::uint32_t id) {
    Tablets& t = tablets();
    const std::lock_guard lock(t.mutex);
    if (id == 0 || id > t.all.size()) return {0, std::string(kPenWithoutTablet), "Pen"};
    return t.all[id - 1];
}

std::vector<PenTablet> pen_tablets() {
    Tablets& t = tablets();
    const std::lock_guard lock(t.mutex);
    return t.all;
}

std::string usb_key(std::uint32_t maker, std::uint32_t model) {
    if (maker == 0 && model == 0) return {};
    char key[24];
    (void)std::snprintf(key, sizeof key, "%04x:%04x", maker, model);
    return key;
}

}  // namespace jage::platform
