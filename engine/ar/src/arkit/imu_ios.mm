// Motion sensors on iOS (manual 40, "The ARKit backend"): 200 Hz CMMotionManager stream for JAGEAR v2 captures.
#import <CoreMotion/CoreMotion.h>
#import <Foundation/Foundation.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>

#include "arkit_translate.hpp"
#include "jage/ar/ar.hpp"
#include "jage/core/diagnostics.hpp"

namespace jage::ar {
namespace {

constexpr std::uint32_t kPeriodUs = 5000;
constexpr NSTimeInterval kIntervalSeconds = 0.005;

struct Sensors {
    std::mutex mutex;
    std::shared_ptr<std::atomic<bool>> active;
    CMMotionManager* manager = nil;
    NSOperationQueue* queue = nil;
};

Sensors& sensors() {
    static Sensors s;
    return s;
}

bool start(ImuSink sink, void* user, std::uint32_t& period_us) {
    @autoreleasepool {
        Sensors& s = sensors();
        const std::lock_guard lock(s.mutex);
        if (s.active != nullptr || sink == nullptr) return false;
        CMMotionManager* manager = [[CMMotionManager alloc] init];
        const BOOL has_accel = manager.isAccelerometerAvailable;
        const BOOL has_gyro = manager.isGyroAvailable;
        if (!has_accel && !has_gyro) {
            core::emit(core::Severity::Warning, "ar", "the motion sensors did not start: no accelerometer and no gyroscope");
            return false;
        }
        NSOperationQueue* queue = [[NSOperationQueue alloc] init];
        queue.name = @"jage-ar-imu";
        queue.maxConcurrentOperationCount = 1;
        queue.qualityOfService = NSQualityOfServiceUserInteractive;
        auto token = std::make_shared<std::atomic<bool>>(true);
        s.active = token;
        s.manager = manager;
        s.queue = queue;
        if (has_accel) {
            manager.accelerometerUpdateInterval = kIntervalSeconds;
            [manager startAccelerometerUpdatesToQueue:queue
                                          withHandler:^(CMAccelerometerData* data, NSError* error) {
                                              if (error != nil || data == nil || !token->load(std::memory_order_acquire)) return;
                                              const ImuSample sample{ImuKind::Accelerometer,
                                                                     arkit::saturate_seconds_to_ns(data.timestamp),
                                                                     arkit::accel_from_cm(data.acceleration.x, data.acceleration.y, data.acceleration.z)};
                                              sink(std::span<const ImuSample>(&sample, 1), user);
                                          }];
        }
        if (has_gyro) {
            manager.gyroUpdateInterval = kIntervalSeconds;
            [manager startGyroUpdatesToQueue:queue
                                 withHandler:^(CMGyroData* data, NSError* error) {
                                     if (error != nil || data == nil || !token->load(std::memory_order_acquire)) return;
                                     const ImuSample sample{ImuKind::Gyroscope,
                                                            arkit::saturate_seconds_to_ns(data.timestamp),
                                                            {static_cast<float>(data.rotationRate.x),
                                                             static_cast<float>(data.rotationRate.y),
                                                             static_cast<float>(data.rotationRate.z)}};
                                     sink(std::span<const ImuSample>(&sample, 1), user);
                                 }];
        }
        period_us = kPeriodUs;
        core::emit(core::Severity::Info, "ar", "motion sensors on their own queue, asked for every 5000 us");
        return true;
    }
}

void stop() {
    @autoreleasepool {
        Sensors& s = sensors();
        const std::lock_guard lock(s.mutex);
        if (s.active == nullptr) return;
        s.active->store(false, std::memory_order_release);
        s.active.reset();
        if (s.manager != nil) {
            [s.manager stopAccelerometerUpdates];
            [s.manager stopGyroUpdates];
        }
        if (s.queue != nil) {
            [s.queue cancelAllOperations];
            [s.queue waitUntilAllOperationsAreFinished];
        }
        s.manager = nil;
        s.queue = nil;
    }
}

const ImuSource g_source{&start, &stop};

struct Registration {
    Registration() noexcept { set_imu_source(&g_source); }
    ~Registration() {
        stop();
        set_imu_source(nullptr);
    }
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
};
const Registration g_registration;

}  // namespace
}  // namespace jage::ar
