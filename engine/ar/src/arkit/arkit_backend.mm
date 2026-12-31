// ARKit backend registration on iOS (manual 40, "The ARKit backend").
#include "arkit_session.hpp"

namespace jage::ar {
namespace {

std::unique_ptr<Backend> make_arkit_backend() { return arkit::make_session(); }

struct Registration {
    Registration() noexcept { register_backend(BackendKind::ArKit, &make_arkit_backend); }
};
const Registration g_registration;

}  // namespace
}  // namespace jage::ar
