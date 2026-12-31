// Device haptics on Android through the shell's JageHaptics (manual 04, "Device haptics"); every Java call goes through platform::java.
#include <string>
#include <string_view>

#include "jage/platform/java.hpp"

#include "../common/haptics_internal.hpp"

namespace jage::platform::haptics::detail {
namespace {

namespace jv = jage::platform::java;

constexpr std::string_view kClass = "io.jage.shell.JageHaptics";
// JageHaptics.state's bits
constexpr std::int64_t kHasVibrator = 1, kFeedbackOff = 2;

std::string java_error(std::string_view what) {
    const jv::Error& e = jv::last_error();
    std::string out = std::string(what) + ": " + std::string(jv::status_name(e.status));
    if (!e.exception_class.empty()) out += " " + e.exception_class;
    if (!e.message.empty()) out += " " + e.message;
    return out;
}

class AndroidBackend final : public SystemBackend {
public:
    std::string_view name() const noexcept override { return "android"; }

    void state(bool& available, bool& off, std::string& reason) override {
        available = off = false;
        if (!ready(reason)) return;
        jv::Handle activity = 0;
        if (jv::activity(activity) != jv::Status::Ok) { reason = java_error("the activity"); return; }
        const jv::Ref activity_ref(activity);
        const jv::Value arg = jv::Value::object(activity);
        jv::Result r;
        if (jv::call(state_, 0, {&arg, 1}, r) != jv::Status::Ok) { reason = java_error("JageHaptics.state"); return; }
        available = (r.as_integer() & kHasVibrator) != 0;
        off = available && (r.as_integer() & kFeedbackOff) != 0;
        if (!available) reason = "this device has no vibrator";
        else if (off) reason = "the system's touch-feedback setting is off";
    }

    void play(const Play& p) override {
        std::string ignored;
        if (!ready(ignored)) return;
        const jv::Value args[] = {jv::Value::int_(static_cast<std::int32_t>(p.kind)), jv::Value::int_(p.style), jv::Value::int_(static_cast<std::int32_t>(p.ms))};
        jv::Result r;
        (void)jv::call(play_, 0, args, r);
    }

private:
    // The shell's class and its methods, found once; false with the reason when the APK carries no JageHaptics.
    bool ready(std::string& reason) {
        if (resolved_) return true;
        if (missing_) { reason = kMissing; return false; }
        jv::Handle cls = 0;
        const jv::Status found = jv::find_class(kClass, cls);
        const jv::Ref cls_ref(cls);
        if (found == jv::Status::NoClass) {
            missing_ = true;
            reason = kMissing;
            return false;
        }
        if (found != jv::Status::Ok) { reason = java_error("JageHaptics"); return false; }
        const bool ok = jv::find_member(cls, jv::MemberKind::StaticMethod, "state", "(Landroid/app/Activity;)I", state_) == jv::Status::Ok &&
                        jv::find_member(cls, jv::MemberKind::StaticMethod, "play", "(III)V", play_) == jv::Status::Ok;
        if (!ok) { reason = java_error("JageHaptics's methods"); return false; }
        resolved_ = true;
        return true;
    }

    static constexpr std::string_view kMissing = "player.haptics is false in project.json: the APK carries no vibrator shell and no VIBRATE permission";
    bool resolved_ = false, missing_ = false;
    jv::Member state_ = 0, play_ = 0;
};

}  // namespace

std::unique_ptr<SystemBackend> make_builtin_backend() { return std::make_unique<AndroidBackend>(); }
std::string_view builtin_missing_reason() noexcept { return {}; }

}  // namespace jage::platform::haptics::detail
