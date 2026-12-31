#include "jage/framework/hints.hpp"
#include "framework_assets.hpp"

namespace jage::framework {
bool read_menu_markup(std::string_view path, const jage::ui::FileResolver& read, std::string& bytes) {
    if (path != controls_path) return read(path, bytes) && !bytes.empty();
    bytes = assets::controls;
    return true;
}
}  // namespace jage::framework
