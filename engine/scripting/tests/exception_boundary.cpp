// Exception boundary for the scripting test binary: verifies std::runtime_error is caught as std::exception (manual 22).
#include <exception>
#include <stdexcept>
#include <string>

namespace jage::scripting::test_detail {

bool catch_runtime_error_as_exception(std::string& caught) {
    try {
        throw std::runtime_error("jage-runtime-error-probe");
    } catch (const std::exception& e) {
        caught = e.what();
        return true;
    } catch (...) {
        caught = "missed std::exception";
        return false;
    }
}

}  // namespace jage::scripting::test_detail
