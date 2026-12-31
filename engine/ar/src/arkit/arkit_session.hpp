#pragma once
// ARKit device backend factory on iOS (manual 40, "The ARKit backend").
#include <memory>

#include "jage/ar/backend.hpp"

namespace jage::ar::arkit {

[[nodiscard]] std::unique_ptr<Backend> make_session();

}  // namespace jage::ar::arkit
