#pragma once
#include <string>

namespace jage::build {

// The device --install and --launch go to, chosen before the build; both empty: none.
struct DeviceChoice {
    std::string id, name;
    bool first = false;  // the build stopped here: nobody named this device, and no build of this user went to it yet
};

}  // namespace jage::build
