#pragma once
#include "jage/platform/file.hpp"

namespace jage::platform::detail {

// A proposed replacement for a mount, visible only to the thread preparing a release.
class MountPreview {
public:
    MountPreview(std::string_view root, std::shared_ptr<const MountedTree> tree);
    ~MountPreview();
    MountPreview(const MountPreview&) = delete;
    MountPreview& operator=(const MountPreview&) = delete;

private:
    MountHit hit_;
    const MountHit* previous_;
};

}  // namespace jage::platform::detail
