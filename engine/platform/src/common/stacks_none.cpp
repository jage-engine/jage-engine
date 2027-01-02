#include "process_stacks.hpp"

namespace jage::platform::detail {

ProcessStacks read_process_stacks(std::uint32_t, std::intptr_t, const std::string&) {
    ProcessStacks none;
    none.error = "this platform reads no stacks of another process";
    return none;
}

}  // namespace jage::platform::detail
