// Controller rumble on macOS and iOS: a CoreHaptics engine per controller handle, a looping event scaled by the motor strength.
#import <CoreHaptics/CoreHaptics.h>
#import <Foundation/Foundation.h>
#import <GameController/GameController.h>

#include <mutex>

#include "macos_internal.hpp"

namespace jage::platform {
namespace {

// The heavy motor is the left handle, the light one the right handle.
struct Motor {
    CHHapticEngine* engine = nil;
    id<CHHapticAdvancedPatternPlayer> player = nil;
    bool playing = false;
    bool tried = false;  // an engine was asked for once; a handle without one is not asked again
};

struct Channel {
    __weak GCController* controller = nil;
    Motor motor[2];
};

std::mutex g_mutex;
Channel g_channels[8];

// The engine stopped (the app in the background, an audio interruption) or reset (its server restarted): the next drive starts again.
void watch_engine(CHHapticEngine* engine, std::uint32_t index, int handle) {
    __weak CHHapticEngine* weak = engine;
    engine.stoppedHandler = ^(CHHapticEngineStoppedReason) {
        const std::lock_guard lock(g_mutex);
        Motor& m = g_channels[index].motor[handle];
        if (m.engine == weak) m.playing = false;
    };
    engine.resetHandler = ^{
        const std::lock_guard lock(g_mutex);
        Motor& m = g_channels[index].motor[handle];
        if (m.engine == weak) m = Motor{};  // a reset engine's players are gone: the next drive makes the motor again
    };
}

Motor make_motor(GCController* controller, NSString* locality, std::uint32_t index, int handle) {
    Motor m;
    m.tried = true;
    GCDeviceHaptics* haptics = controller.haptics;
    if (haptics == nil) return m;
    NSString* use = [haptics.supportedLocalities containsObject:locality] ? locality : GCHapticsLocalityDefault;
    if (![haptics.supportedLocalities containsObject:use]) return m;
    CHHapticEngine* engine = [haptics createEngineWithLocality:use];
    if (engine == nil) return m;
    engine.autoShutdownEnabled = YES;
    watch_engine(engine, index, handle);
    NSError* error = nil;
    if (![engine startAndReturnError:&error]) return m;
    CHHapticEvent* event = [[CHHapticEvent alloc] initWithEventType:CHHapticEventTypeHapticContinuous
                                                         parameters:@[[[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticIntensity value:1.0f],
                                                                      [[CHHapticEventParameter alloc] initWithParameterID:CHHapticEventParameterIDHapticSharpness value:0.5f]]
                                                       relativeTime:0
                                                           duration:10.0];
    CHHapticPattern* pattern = [[CHHapticPattern alloc] initWithEvents:@[event] parameters:@[] error:&error];
    if (pattern == nil) return m;
    id<CHHapticAdvancedPatternPlayer> player = [engine createAdvancedPlayerWithPattern:pattern error:&error];
    if (player == nil) return m;
    player.loopEnabled = YES;
    m.engine = engine;
    m.player = player;
    return m;
}

void drive(Motor& m, float strength) {
    if (m.player == nil) return;
    NSError* error = nil;
    if (strength <= 0.0f) {
        if (m.playing) { [m.player stopAtTime:CHHapticTimeImmediate error:&error]; m.playing = false; }
        return;
    }
    CHHapticDynamicParameter* intensity = [[CHHapticDynamicParameter alloc] initWithParameterID:CHHapticDynamicParameterIDHapticIntensityControl value:strength relativeTime:0];
    [m.player sendParameters:@[intensity] atTime:CHHapticTimeImmediate error:&error];
    if (m.playing) return;
    if ([m.player startAtTime:CHHapticTimeImmediate error:&error]) m.playing = true;
    else if ([m.engine startAndReturnError:&error] && [m.player startAtTime:CHHapticTimeImmediate error:&error]) m.playing = true;  // a stopped engine starts again first
}

}  // namespace

void macos_set_rumble(std::uint32_t index, float low, float high) {
    if (index >= 8) return;
    @autoreleasepool {
        std::lock_guard lock(g_mutex);
        NSArray<GCController*>* pads = GCController.controllers;
        Channel& c = g_channels[index];
        GCController* controller = index < pads.count ? pads[index] : nil;
        if (controller != c.controller) {
            for (Motor& m : c.motor) { if (m.player != nil && m.playing) [m.player stopAtTime:CHHapticTimeImmediate error:nil]; m = Motor{}; }
            c.controller = controller;
        }
        if (controller == nil) return;
        const float strength[2] = {low, high};
        NSString* locality[2] = {GCHapticsLocalityLeftHandle, GCHapticsLocalityRightHandle};
        for (int i = 0; i < 2; ++i) {
            if (!c.motor[i].tried && strength[i] > 0.0f) c.motor[i] = make_motor(controller, locality[i], index, i);
            drive(c.motor[i], strength[i] < 0.0f ? 0.0f : strength[i] > 1.0f ? 1.0f : strength[i]);
        }
    }
}

bool macos_haptics_available() {
    @autoreleasepool {
        for (GCController* c in GCController.controllers) if (c.haptics != nil) return true;
        return false;
    }
}

}  // namespace jage::platform
