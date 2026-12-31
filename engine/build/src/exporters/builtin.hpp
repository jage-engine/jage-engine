#pragma once
// The in-tree exporters and layout forms (manual 28, "Exporters"); each lives in its folder below exporters/.
#include <span>

#include "jage/build/exporter.hpp"

namespace jage::build::detail {

[[nodiscard]] std::span<const Exporter* const> builtin_exporters() noexcept;

const Exporter& macos_exporter() noexcept;
const Exporter& windows_exporter() noexcept;
const Exporter& linux_exporter() noexcept;
const Exporter& android_exporter() noexcept;
const Exporter& ios_exporter() noexcept;
const Exporter& web_exporter() noexcept;
extern const LayoutForm kBundleForm;
extern const LayoutForm kPackageForm;
extern const LayoutForm kPackageFormArm32;
extern const LayoutForm kIosForm;

}  // namespace jage::build::detail
