// The gallery and share sheet on Android through the shell's JageShare (manual 04, "Gallery and share sheet"); every Java call goes through platform::java.
#include <android/api-level.h>

#include <charconv>
#include <string>
#include <string_view>
#include <vector>

#include "jage/platform/java.hpp"

#include "../common/share_internal.hpp"

namespace jage::platform::share::detail {
namespace {

namespace jv = jage::platform::java;

constexpr std::string_view kClass = "io.jage.shell.JageShare";
constexpr std::string_view kStoragePermission = "android.permission.WRITE_EXTERNAL_STORAGE";
// MediaStore takes an app's new items without a permission from Android 10 (API 29) on
constexpr int kScopedStorageApi = 29;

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

    void capabilities(bool& gallery, bool& sheet, std::string& reason) override {
        gallery = sheet = false;
        if (!ready(reason)) return;
        gallery = sheet = true;
    }

    bool albums(std::string& reason) override { return ready(reason); }

    void save(const SaveRequest& r) override {
        std::string why;
        if (!ready(why)) return report(r.id, Outcome::Failed, why);
        if (android_get_device_api_level() >= kScopedStorageApi) return start_save(r);
        waiting_ = r;
        asking_ = true;
    }

    void open(const SheetRequest& r) override {
        std::string why;
        if (!ready(why)) return report(r.id, Outcome::Failed, why);
        jv::Handle activity = 0;
        if (jv::activity(activity) != jv::Status::Ok) return report(r.id, Outcome::Failed, java_error("the activity"));
        const jv::Ref activity_ref(activity);
        std::vector<jv::Value> paths, mimes;
        for (const std::string& p : r.paths) paths.push_back(jv::Value::string(std::string_view(p)));
        for (const std::string& m : r.mimes) mimes.push_back(jv::Value::string(std::string_view(m)));
        const jv::Value args[] = {jv::Value::object(activity), jv::Value::long_(static_cast<std::int64_t>(r.id)), jv::Value::string(std::string_view(r.subject)),
                                  jv::Value::string(std::string_view(r.text)), jv::Value::strings(paths), jv::Value::strings(mimes)};
        jv::Result ignored;
        if (jv::call(share_, 0, args, ignored) != jv::Status::Ok) report(r.id, Outcome::Failed, java_error("JageShare.share"));
    }

    void pump() override {
        if (asking_) ask();
        for (;;) {
            jv::Result r;
            if (jv::call(take_, 0, {}, r) != jv::Status::Ok) return;
            const std::string line = r.as_utf8();
            if (line.empty()) return;
            deliver(line);
        }
    }

private:
    // The shell's class and its methods, found once; false with the reason when the APK carries no JageShare.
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
        if (found != jv::Status::Ok) { reason = java_error("JageShare"); return false; }
        const bool ok = jv::find_member(cls, jv::MemberKind::StaticMethod, "save", "(Landroid/app/Activity;JLjava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Z)V", save_) == jv::Status::Ok &&
                        jv::find_member(cls, jv::MemberKind::StaticMethod, "share", "(Landroid/app/Activity;JLjava/lang/String;Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;)V", share_) == jv::Status::Ok &&
                        jv::find_member(cls, jv::MemberKind::StaticMethod, "take", "()Ljava/lang/String;", take_) == jv::Status::Ok;
        if (!ok) { reason = java_error("JageShare's methods"); return false; }
        resolved_ = true;
        return true;
    }

    void start_save(const SaveRequest& r) {
        jv::Handle activity = 0;
        if (jv::activity(activity) != jv::Status::Ok) return report(r.id, Outcome::Failed, java_error("the activity"));
        const jv::Ref activity_ref(activity);
        const jv::Value args[] = {jv::Value::object(activity), jv::Value::long_(static_cast<std::int64_t>(r.id)), jv::Value::string(std::string_view(r.path)),
                                  jv::Value::string(std::string_view(r.name)), jv::Value::string(std::string_view(r.mime)), jv::Value::string(std::string_view(r.album)),
                                  jv::Value::boolean(r.media == Media::Video)};
        jv::Result ignored;
        if (jv::call(save_, 0, args, ignored) != jv::Status::Ok) report(r.id, Outcome::Failed, java_error("JageShare.save"));
    }

    // Android 9 and older: the storage permission through the activity's dialog, asked again at each pump until answered.
    void ask() {
        jv::Handle activity = 0;
        if (jv::activity(activity) != jv::Status::Ok) return;  // recreated: asked again at the next pump
        const jv::Ref activity_ref(activity);
        if (permission_ == 0) {
            jv::Handle cls = 0;
            if (jv::class_of(activity, cls) != jv::Status::Ok) return;
            const jv::Ref cls_ref(cls);
            if (jv::find_member(cls, jv::MemberKind::Method, "jagePermission", "(Ljava/lang/String;)I", permission_) != jv::Status::Ok) {
                asking_ = false;
                return report(waiting_.id, Outcome::Failed, java_error("the activity's jagePermission"));
            }
        }
        const jv::Value arg = jv::Value::string(kStoragePermission);
        jv::Result answer;
        if (jv::call(permission_, activity, {&arg, 1}, answer) != jv::Status::Ok) {
            asking_ = false;
            return report(waiting_.id, Outcome::Failed, java_error("jagePermission"));
        }
        if (answer.as_integer() < 0) return;
        asking_ = false;
        if (answer.as_integer() == 0) return report(waiting_.id, Outcome::Denied, "the storage permission was refused; Android 9 and older ask for it once per start of the app");
        start_save(waiting_);
    }

    // "id<TAB>outcome<TAB>detail" from JageShare.post
    static void deliver(std::string_view line) {
        const std::size_t a = line.find('\t');
        const std::size_t b = a == std::string_view::npos ? a : line.find('\t', a + 1);
        if (b == std::string_view::npos) return;
        RequestId id = 0;
        unsigned outcome = 0;
        std::from_chars(line.data(), line.data() + a, id);
        std::from_chars(line.data() + a + 1, line.data() + b, outcome);
        if (outcome > static_cast<unsigned>(Outcome::Failed)) return;
        report(id, static_cast<Outcome>(outcome), std::string(line.substr(b + 1)));
    }

    static constexpr std::string_view kMissing = "player.share is false in project.json: the APK carries no gallery or share shell";
    bool resolved_ = false, missing_ = false;
    jv::Member save_ = 0, share_ = 0, take_ = 0, permission_ = 0;
    SaveRequest waiting_;
    bool asking_ = false;
};

}  // namespace

std::unique_ptr<SystemBackend> make_builtin_backend() { return std::make_unique<AndroidBackend>(); }
std::string_view builtin_missing_reason() noexcept { return {}; }

}  // namespace jage::platform::share::detail
