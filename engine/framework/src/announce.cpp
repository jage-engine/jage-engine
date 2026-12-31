#include "jage/framework/accessibility.hpp"
#include "jage/platform/java.hpp"
#include "jage/platform/time.hpp"

namespace jage::framework {
namespace {
// A screen reader has touch exploration on; the other accessibility services leave it off.
bool touch_exploration() {
    namespace java = jage::platform::java;
    java::Handle activity = 0, type = 0;
    if (!java::available() || java::activity(activity) != java::Status::Ok) return false;
    const java::Ref owner(activity);
    if (java::class_of(activity, type) != java::Status::Ok) return false;
    const java::Ref owner_type(type);
    java::Member method{};
    const java::Value name[]{java::Value::string(std::string_view("accessibility"))};
    java::Result manager, exploring;
    if (java::find_member(type, java::MemberKind::Method, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;", method) != java::Status::Ok ||
        java::call(method, activity, name, manager) != java::Status::Ok || manager.as_object() == 0) return false;
    const java::Ref service(manager.as_object());
    java::Handle service_class = 0;
    if (java::class_of(manager.as_object(), service_class) != java::Status::Ok) return false;
    const java::Ref service_type(service_class);
    return java::find_member(service_class, java::MemberKind::Method, "isTouchExplorationEnabled", "()Z", method) == java::Status::Ok &&
           java::call(method, manager.as_object(), {}, exploring) == java::Status::Ok && exploring.as_bool();
}
}  // namespace

bool TouchExploration::on(std::int64_t now_ns) {
    constexpr std::int64_t second = 1'000'000'000;
    if (!asked_ || now_ns - asked_ns_ >= second) {
        on_ = touch_exploration();
        asked_ns_ = now_ns;
        asked_ = true;
    }
    return on_;
}

bool reader_running() {
    static TouchExploration reader;
    return reader.on(jage::platform::monotonic_ns());
}

bool reader_confirmed() { return reader_running(); }

void announce(std::string_view text) {
#if defined(__ANDROID__)
    namespace java = jage::platform::java;
    java::Handle activity = 0, cls = 0;
    if (text.empty() || java::activity(activity) != java::Status::Ok) return;
    java::Ref owner(activity);
    if (java::class_of(activity, cls) != java::Status::Ok) return;
    java::Ref type(cls);
    java::Member method{};
    if (java::find_member(cls, java::MemberKind::Method, "jageAnnounce", "(Ljava/lang/String;)V", method) != java::Status::Ok) return;
    const java::Value args[]{java::Value::string(text)};
    java::Result result;
    (void)java::call(method, activity, args, result);
#else
    (void)text;
#endif
}
}  // namespace jage::framework
