#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>

#include "jage/core/diagnostics.hpp"
#include "jage/jobs/jobs.hpp"

namespace jage::water::detail {

// One producer per request. A reader never touches the payload until it has been published.
template<class T> class WaterAsset {
public:
    explicit WaterAsset(std::uint64_t id) : id_(id) {}
    [[nodiscard]] std::uint64_t id() const { return id_; }
    void publish(std::shared_ptr<const T> value) {
        data_ = std::move(value);
        ready_.store(true, std::memory_order_release);
    }
    [[nodiscard]] std::shared_ptr<const T> read() const {
        return ready_.load(std::memory_order_acquire) ? data_ : nullptr;
    }

private:
    std::uint64_t id_;
    std::shared_ptr<const T> data_;
    std::atomic<bool> ready_{false};
};

// The owning world serializes changes to its per-entity bindings.
template<class T> class WaterBinding {
public:
    void bind(std::shared_ptr<const WaterAsset<T>> asset) {
        if (asset_ && asset && asset_->id() == asset->id()) {
            if (auto old = asset_->read()) previous_ = std::move(old);
        } else previous_.reset();
        asset_ = std::move(asset);
    }
    void set(std::shared_ptr<const T> value) { override_ = std::move(value); }
    void clear() { override_.reset(); }
    [[nodiscard]] std::shared_ptr<const T> read(std::uint64_t id) {
        return override_ ? override_ : read_asset(id);
    }
    [[nodiscard]] std::shared_ptr<const T> read_asset(std::uint64_t id) {
        if (!asset_ || id != asset_->id()) return {};
        if (auto data = asset_->read()) {
            previous_.reset();
            return data;
        }
        return previous_;
    }

private:
    std::shared_ptr<const WaterAsset<T>> asset_;
    std::shared_ptr<const T> previous_, override_;
};

void water_assets_changed();

bool queue_water_asset(std::function<void()> load);

// Capture the project root and owned inputs, never the world or its components.
inline void prepare_water_asset(bool on_worker, std::function<bool(std::string&)> read, std::shared_ptr<std::atomic_bool> done = {}) {
    auto load = [read = std::move(read), done] {
        std::string error;
        if (!read(error)) core::emit(core::Severity::Error, "water", error);
        if (done) {
            done->store(true, std::memory_order_release);
            done->notify_all();
        }
    };
    if (on_worker) load();
    else if (!queue_water_asset([load = std::move(load)] { load(); water_assets_changed(); })) {
        core::emit(core::Severity::Error, "water", "could not start a water asset reader");
        if (done) {
            done->store(true, std::memory_order_release);
            done->notify_all();
        }
    }
}

}  // namespace jage::water::detail
