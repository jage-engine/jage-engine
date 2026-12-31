// The motion sensors on Android (manual 40, "Ride recordings"): accelerometer and gyroscope on a thread of their own with its looper.
#include <android/api-level.h>
#include <android/looper.h>
#include <android/sensor.h>
#include <dlfcn.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <vector>

#include "jage/ar/ar.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/thread.hpp"

namespace jage::ar {
namespace {

constexpr int kQueueIdent = 1;
// 200 Hz: the rate an app targeting API 31 or newer gets without HIGH_SAMPLING_RATE_SENSORS (developer.android.com, sensors overview)
constexpr std::int32_t kPeriodLimitUs = 5000;
constexpr int kBatch = 64;

struct Sensors {
    std::mutex mutex;  // start and stop
    ImuSink sink = nullptr;
    void* user = nullptr;
    platform::ThreadHandle thread{};
    std::atomic<bool> stop{false};
    ALooper* looper = nullptr;
    bool running = false;
    std::mutex ready_mutex;
    std::condition_variable ready_cv;
    int ready = 0;  // 0 starting, 1 running, -1 failed
    std::uint32_t period_us = 0;
    std::string failure;
};
Sensors g_sensors;

// The process name is the package's for an app's main process.
std::string package_name() {
    std::string name;
    if (std::FILE* f = std::fopen("/proc/self/cmdline", "rb")) {
        for (int c = std::fgetc(f); c != EOF && c != 0; c = std::fgetc(f)) name.push_back(static_cast<char>(c));
        std::fclose(f);
    }
    return name;
}

void signal(int state, std::uint32_t period, std::string failure) {
    Sensors& s = g_sensors;
    {
        const std::lock_guard lock(s.ready_mutex);
        s.ready = state;
        s.period_us = period;
        s.failure = std::move(failure);
    }
    s.ready_cv.notify_all();
}

ASensorManager* acquire_sensor_manager() {
    using ForPackageFn = ASensorManager* (*)(const char*);
    static const ForPackageFn for_package = android_get_device_api_level() >= 26
        ? reinterpret_cast<ForPackageFn>(::dlsym(RTLD_DEFAULT, "ASensorManager_getInstanceForPackage"))
        : nullptr;
    if (for_package != nullptr) return for_package(package_name().c_str());
    return ASensorManager_getInstance();
}

bool register_sensor(ASensorEventQueue* queue, const ASensor* sensor, std::int32_t period_us) {
    using RegisterFn = int (*)(ASensorEventQueue*, const ASensor*, std::int32_t, std::int64_t);
    static const RegisterFn reg = android_get_device_api_level() >= 26
        ? reinterpret_cast<RegisterFn>(::dlsym(RTLD_DEFAULT, "ASensorEventQueue_registerSensor"))
        : nullptr;
    if (reg != nullptr) return reg(queue, sensor, period_us, 0) >= 0;
    if (ASensorEventQueue_enableSensor(queue, sensor) < 0) return false;
    if (ASensorEventQueue_setEventRate(queue, sensor, period_us) < 0) {
        (void)ASensorEventQueue_disableSensor(queue, sensor);
        return false;
    }
    return true;
}

void run(void*) {
    Sensors& s = g_sensors;
    platform::set_current_thread_name("jage-ar-imu");
    ASensorManager* manager = acquire_sensor_manager();
    const ASensor* sensors[2] = {manager != nullptr ? ASensorManager_getDefaultSensor(manager, ASENSOR_TYPE_ACCELEROMETER) : nullptr,
                                 manager != nullptr ? ASensorManager_getDefaultSensor(manager, ASENSOR_TYPE_GYROSCOPE) : nullptr};
    ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    ASensorEventQueue* queue = manager != nullptr && looper != nullptr && (sensors[0] != nullptr || sensors[1] != nullptr)
                                   ? ASensorManager_createEventQueue(manager, looper, kQueueIdent, nullptr, nullptr)
                                   : nullptr;
    std::int32_t period = 0;
    int registered = 0;
    for (const ASensor* sensor : sensors) {
        if (queue == nullptr || sensor == nullptr) continue;
        const std::int32_t p = std::max(kPeriodLimitUs, ASensor_getMinDelay(sensor));
        if (!register_sensor(queue, sensor, p)) continue;
        period = std::max(period, p);
        ++registered;
    }
    if (registered == 0) {
        if (queue != nullptr) ASensorManager_destroyEventQueue(manager, queue);
        signal(-1, 0, manager == nullptr ? "no sensor manager" : sensors[0] == nullptr && sensors[1] == nullptr ? "no accelerometer and no gyroscope" : "the sensors refused the queue");
        return;
    }
    ALooper_acquire(looper);
    {
        const std::lock_guard lock(s.ready_mutex);
        s.looper = looper;
    }
    signal(1, static_cast<std::uint32_t>(period), {});
    ASensorEvent events[kBatch];
    std::vector<ImuSample> batch;
    batch.reserve(kBatch);
    while (!s.stop.load(std::memory_order_acquire)) {
        if (ALooper_pollOnce(-1, nullptr, nullptr, nullptr) != kQueueIdent) continue;
        for (ssize_t n = ASensorEventQueue_getEvents(queue, events, kBatch); n > 0; n = ASensorEventQueue_getEvents(queue, events, kBatch)) {
            batch.clear();
            for (ssize_t i = 0; i < n; ++i) {
                const ASensorEvent& e = events[i];
                if (e.type == ASENSOR_TYPE_ACCELEROMETER) batch.push_back({ImuKind::Accelerometer, e.timestamp, {e.acceleration.x, e.acceleration.y, e.acceleration.z}});
                else if (e.type == ASENSOR_TYPE_GYROSCOPE) batch.push_back({ImuKind::Gyroscope, e.timestamp, {e.gyro.x, e.gyro.y, e.gyro.z}});
            }
            if (!batch.empty()) s.sink(batch, s.user);
        }
    }
    for (const ASensor* sensor : sensors)
        if (sensor != nullptr) (void)ASensorEventQueue_disableSensor(queue, sensor);
    ASensorManager_destroyEventQueue(manager, queue);
}

bool start(ImuSink sink, void* user, std::uint32_t& period_us) {
    Sensors& s = g_sensors;
    const std::lock_guard lock(s.mutex);
    if (s.running || sink == nullptr) return false;
    s.sink = sink;
    s.user = user;
    s.stop.store(false, std::memory_order_release);
    s.ready = 0;
    if (!platform::start_thread_with_stack(platform::ThreadKind::Service, std::size_t{256} << 10, &run, nullptr, s.thread)) return false;
    std::unique_lock wait(s.ready_mutex);
    s.ready_cv.wait(wait, [] { return g_sensors.ready != 0; });
    if (s.ready < 0) {
        const std::string why = s.failure;
        wait.unlock();
        platform::join_thread(s.thread);
        core::emit(core::Severity::Warning, "ar", "the motion sensors did not start: " + why);
        return false;
    }
    period_us = s.period_us;
    s.running = true;
    core::emit(core::Severity::Info, "ar", "motion sensors on their own thread, asked for every " + std::to_string(period_us) + " us");
    return true;
}

void stop() {
    Sensors& s = g_sensors;
    const std::lock_guard lock(s.mutex);
    if (!s.running) return;
    s.stop.store(true, std::memory_order_release);
    ALooper* looper = nullptr;
    {
        const std::lock_guard ready(s.ready_mutex);
        looper = s.looper;
        s.looper = nullptr;
    }
    if (looper != nullptr) ALooper_wake(looper);
    platform::join_thread(s.thread);
    if (looper != nullptr) ALooper_release(looper);
    s.running = false;
}

const ImuSource g_source{&start, &stop};

struct Registration {
    Registration() noexcept { set_imu_source(&g_source); }
    ~Registration() { set_imu_source(nullptr); }
    Registration(const Registration&) = delete;
    Registration& operator=(const Registration&) = delete;
};
const Registration g_registration;

}  // namespace
}  // namespace jage::ar
