#pragma once
#include <string>

namespace jage::build {

// A tool of the build machine that a platform's builds run beside the engine (an SDK, a toolchain), named in its export package (manual 28, "Export packages").
struct HostTool {
    std::string name, version, purpose;  // version empty: any
};

}  // namespace jage::build
