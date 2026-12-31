// Device haptics (manual 04, "Device haptics"): the length check, the null backend's record, the touch-feedback setting, a desktop's stated refusal.
#include <limits>
#include <string>
#include <vector>

#include "jage/platform/haptics.hpp"
#include "jage/test/test.hpp"

#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif

namespace {

namespace hp = jage::platform::haptics;
namespace nb = jage::platform::haptics::null_backend;

bool same(const hp::Play& p, hp::Kind kind, std::uint8_t style, std::uint32_t ms) { return p.kind == kind && p.style == style && p.ms == ms; }

}  // namespace

// Acceptance: a vibration's length is checked before any backend sees it, rounded to whole milliseconds, with the reason.
JAGE_TEST(haptics, a_vibration_lasts_more_than_zero_and_at_most_five_seconds) {
    std::uint32_t ms = 7;
    std::string error;
    JAGE_CHECK(hp::check_vibrate(0.4f, ms, error) == hp::Status::Ok && ms == 400);
    JAGE_CHECK(hp::check_vibrate(0.0001f, ms, error) == hp::Status::Ok && ms == 1);
    JAGE_CHECK(hp::check_vibrate(5.0f, ms, error) == hp::Status::Ok && ms == hp::kMaxVibrateMs);
    JAGE_CHECK(hp::check_vibrate(5.01f, ms, error) == hp::Status::InvalidRequest && ms == 0 && error == "a vibration lasts at most 5 seconds");
    JAGE_CHECK(hp::check_vibrate(0.0f, ms, error) == hp::Status::InvalidRequest && error == "a vibration lasts more than 0 seconds");
    JAGE_CHECK(hp::check_vibrate(-1.0f, ms, error) == hp::Status::InvalidRequest);
    JAGE_CHECK(hp::check_vibrate(std::numeric_limits<float>::quiet_NaN(), ms, error) == hp::Status::InvalidRequest);
    JAGE_CHECK(hp::check_vibrate(std::numeric_limits<float>::infinity(), ms, error) == hp::Status::InvalidRequest);
}

// Acceptance: the null backend records every accepted effect in order; Off and NotSupported play nothing and say why.
JAGE_TEST(haptics, the_null_backend_records_what_it_plays_and_follows_the_touch_feedback_setting) {
    hp::select(hp::Backend::Null);
    nb::configure({});
    const hp::Availability on = hp::availability();
    JAGE_CHECK(on.available && !on.off && on.backend == "null" && on.reason.empty());
    JAGE_CHECK(hp::impact(hp::Impact::Light) == hp::Status::Ok && hp::impact(hp::Impact::Heavy) == hp::Status::Ok && hp::selection() == hp::Status::Ok);
    JAGE_CHECK(hp::notification(hp::Notification::Error) == hp::Status::Ok && hp::vibrate(0.25f) == hp::Status::Ok && hp::vibrate(9.0f) == hp::Status::InvalidRequest);
    std::vector<hp::Play> got = nb::played();
    JAGE_CHECK(got.size() == 5);
    if (got.size() == 5)
        JAGE_CHECK(same(got[0], hp::Kind::Impact, 0, 0) && same(got[1], hp::Kind::Impact, 2, 0) && same(got[2], hp::Kind::Selection, 0, 0) &&
                   same(got[3], hp::Kind::Notification, 2, 0) && same(got[4], hp::Kind::Vibrate, 0, 250));
    nb::configure({.available = true, .off = true, .reason = ""});
    const hp::Availability off = hp::availability();
    JAGE_CHECK(off.available && off.off && off.reason == "the null backend is configured with the touch-feedback setting off");
    JAGE_CHECK(hp::selection() == hp::Status::Off && hp::vibrate(1.0f) == hp::Status::Off && nb::played().empty());
    nb::configure({.available = false, .off = true, .reason = "no vibrator here"});
    const hp::Availability none = hp::availability();
    JAGE_CHECK(!none.available && !none.off && none.reason == "no vibrator here" && hp::impact(hp::Impact::Medium) == hp::Status::NotSupported && nb::played().empty());
    nb::configure({});
    for (int i = 0; i < 300; ++i) JAGE_CHECK(hp::vibrate(static_cast<float>(i + 1) / 1000.0f) == hp::Status::Ok);
    got = nb::played();
    JAGE_CHECK(got.size() == nb::kMaxPlayed && got.front().ms == 45 && got.back().ms == 300);
    hp::select(hp::Backend::System);
    JAGE_CHECK(hp::selected() == hp::Backend::System);
}

// Acceptance: a desktop build drives no device haptics and says why; selecting the null backend leaves the system answer alone.
JAGE_TEST(haptics, a_desktop_refuses_with_a_stated_reason_and_plays_nothing) {
    hp::select(hp::Backend::System);
    const hp::Availability a = hp::availability();
    const hp::Availability system = hp::system_availability();
    JAGE_CHECK(a.backend == system.backend && a.reason == system.reason);
#if !defined(__ANDROID__) && !(defined(__APPLE__) && TARGET_OS_IOS)
#if defined(JAGE_PROFILE_server)
    JAGE_CHECK(!a.available && a.backend == "none" && a.reason == "the server profile drives no device haptics");
#else
    JAGE_CHECK(!a.available && a.backend == "none" && a.reason.find("Android and iOS only") != std::string::npos);
#endif
    JAGE_CHECK(hp::impact(hp::Impact::Medium) == hp::Status::NotSupported && hp::selection() == hp::Status::NotSupported &&
               hp::notification(hp::Notification::Success) == hp::Status::NotSupported && hp::vibrate(0.5f) == hp::Status::NotSupported);
#endif
    hp::select(hp::Backend::Null);
    nb::configure({});
    JAGE_CHECK(hp::system_availability().backend == system.backend);
    hp::select(hp::Backend::System);
    hp::shutdown();
}
