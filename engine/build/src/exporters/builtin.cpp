// The table of the in-tree exporters, in the order `jage build` names them, and of their layout forms.
#include "builtin.hpp"

namespace jage::build {

std::span<const LayoutForm> layout_forms() noexcept {
    static const LayoutForm kForms[] = {detail::kBundleForm, detail::kPackageForm, detail::kPackageFormArm32, detail::kIosForm};
    return kForms;
}

namespace detail {

std::span<const Exporter* const> builtin_exporters() noexcept {
    static const Exporter* const kExporters[] = {&macos_exporter(), &windows_exporter(), &linux_exporter(), &android_exporter(), &ios_exporter(), &web_exporter()};
    return kExporters;
}

}  // namespace detail
}  // namespace jage::build
