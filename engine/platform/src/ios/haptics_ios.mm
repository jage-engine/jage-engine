// Device haptics on iOS through UIKit's feedback generators and a CoreHaptics engine for timed vibrations (manual 04, "Device haptics").
#import <CoreHaptics/CoreHaptics.h>
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>

#include <cstdint>
#include <string>

#include "../common/haptics_internal.hpp"

namespace jage::platform::haptics::detail {
namespace {

// Main thread only: the generators, prepared after each use so the next one fires without the engine's wake-up delay.
UIImpactFeedbackGenerator* g_impact[3] = {nil, nil, nil};
UISelectionFeedbackGenerator* g_selection = nil;
UINotificationFeedbackGenerator* g_notification = nil;
CHHapticEngine* g_engine = nil;

void make_generators() {
    if (g_selection != nil) return;
    g_impact[0] = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight];
    g_impact[1] = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleMedium];
    g_impact[2] = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleHeavy];
    g_selection = [[UISelectionFeedbackGenerator alloc] init];
    g_notification = [[UINotificationFeedbackGenerator alloc] init];
    [g_selection prepare];
    [g_impact[1] prepare];
}

// A continuous event of ms milliseconds at full strength; the engine is made again after the system stopped or reset it.
void vibrate_on_main(std::uint32_t ms) {
    NSError* error = nil;
    if (g_engine == nil) {
        g_engine = [[CHHapticEngine alloc] initAndReturnError:&error];
        if (g_engine == nil) return;
        g_engine.playsHapticsOnly = YES;
        g_engine.stoppedHandler = ^(CHHapticEngineStoppedReason reason) {
            (void)reason;
            dispatch_async(dispatch_get_main_queue(), ^{ g_engine = nil; });
        };
        g_engine.resetHandler = ^{
            dispatch_async(dispatch_get_main_queue(), ^{ g_engine = nil; });
        };
    }
    if (![g_engine startAndReturnError:&error]) return;
    CHHapticEventParameter* intensity = [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticIntensity value:1.0f];
    CHHapticEvent* event = [[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous parameters:@[ intensity ] relativeTime:0.0
                                                           duration:static_cast<NSTimeInterval>(ms) / 1000.0];
    CHHapticPattern* pattern = [[CHHapticPattern alloc] initWithEvents:@[ event ] parameters:@[] error:&error];
    if (pattern == nil) return;
    id<CHHapticPatternPlayer> player = [g_engine createPlayerWithPattern:pattern error:&error];
    if (player != nil) [player startAtTime:CHHapticTimeImmediate error:&error];
}

void play_on_main(int kind, int style, std::uint32_t ms) {
    make_generators();
    switch (static_cast<Kind>(kind)) {
        case Kind::Impact:
            [g_impact[style] impactOccurred];
            [g_impact[style] prepare];
            break;
        case Kind::Selection:
            [g_selection selectionChanged];
            [g_selection prepare];
            break;
        case Kind::Notification: {
            const UINotificationFeedbackType types[] = {UINotificationFeedbackTypeSuccess, UINotificationFeedbackTypeWarning, UINotificationFeedbackTypeError};
            [g_notification notificationOccurred:types[style]];
            [g_notification prepare];
            break;
        }
        case Kind::Vibrate: vibrate_on_main(ms); break;
    }
}

class IosBackend final : public SystemBackend {
public:
    IosBackend() {
        enabled_ = [[NSBundle.mainBundle objectForInfoDictionaryKey:@"JageHaptics"] boolValue];
        hardware_ = CHHapticEngine.capabilitiesForHardware.supportsHaptics;
        if (enabled_ && hardware_) dispatch_async(dispatch_get_main_queue(), ^{ make_generators(); });
    }

    std::string_view name() const noexcept override { return "ios"; }

    void state(bool& available, bool& off, std::string& reason) override {
        off = false;
        available = enabled_ && hardware_;
        if (!enabled_) reason = "player.haptics is false in project.json: the bundle's Info.plist carries no JageHaptics";
        else if (!hardware_) reason = "this device has no Taptic Engine";
    }

    void play(const Play& p) override {
        const int kind = static_cast<int>(p.kind), style = p.style;
        const std::uint32_t ms = p.ms;
        dispatch_async(dispatch_get_main_queue(), ^{ play_on_main(kind, style, ms); });
    }

private:
    bool enabled_ = false, hardware_ = false;
};

}  // namespace

std::unique_ptr<SystemBackend> make_builtin_backend() { return std::make_unique<IosBackend>(); }
std::string_view builtin_missing_reason() noexcept { return {}; }

}  // namespace jage::platform::haptics::detail
