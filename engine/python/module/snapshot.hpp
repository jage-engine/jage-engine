#pragma once
#include <memory>

#include "jage/ecs/snapshot.hpp"

namespace jage::python {

struct PySnapshot {
    std::shared_ptr<const ecs::Snapshot> snapshot;
};

}  // namespace jage::python
