#pragma once
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

#include "jage/framework/privacy.hpp"

namespace jage::framework {
std::string utc(bool file = false);
std::string support_action(std::string_view op, std::string_view data);

// The age bound of the queue: seven days, or the project's retentionDays when that is shorter.
[[nodiscard]] std::int64_t queue_max_age_seconds(int retention_days);
// The one expiry check: not a YYYY-MM-DDTHH:MM:SSZ time, older than the bound, or over 300 seconds ahead of the clock.
[[nodiscard]] bool queue_item_expired(std::string_view time_utc, std::int64_t now_ns, std::int64_t max_age_ns);

struct PrivacyStoreOptions {
    std::string root;
    std::string config_json;
    std::string game_version;
    std::function<std::int64_t()> wall_ns;
    std::function<std::int64_t()> monotonic_ns;
    std::function<int(std::string_view url, std::string_view bearer, std::string_view body)> post;
};

class PrivacyStore {
public:
    explicit PrivacyStore(PrivacyStoreOptions options);
    ~PrivacyStore();
    PrivacyStore(const PrivacyStore&) = delete;
    PrivacyStore& operator=(const PrivacyStore&) = delete;

    [[nodiscard]] Consent consent() const;
    [[nodiscard]] std::int64_t max_age_seconds() const;
    [[nodiscard]] std::size_t queued_count() const;
    void restore();
    [[nodiscard]] bool save();
    [[nodiscard]] bool set_consent(bool crashes, bool usage);
    [[nodiscard]] bool track(std::string_view name, std::string_view value);
    void record_crash(std::string_view kind, std::string_view type, std::string_view message);
    // Sends one batch; asked is what flush() does.
    [[nodiscard]] bool deliver_once(bool asked = false);
    void flush();
    // One look of the sending worker at its clock: true when a turn was due and sent a batch.
    [[nodiscard]] bool work();
    void stop();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace jage::framework
