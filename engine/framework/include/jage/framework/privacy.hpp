#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/schema/schema.hpp"

namespace jage::framework {

inline constexpr std::int64_t kPrivacyQueueMaxAgeSeconds = 7 * 86400;
inline constexpr std::size_t kPrivacyQueueMaxItems = 100;
inline constexpr std::size_t kPrivacyQueueMaxBytes = 65536;

struct Consent {
    bool configured = false, answered = false, crashes = false, usage = false;
};
[[nodiscard]] Consent consent();
[[nodiscard]] bool set_consent(bool crashes, bool usage);
[[nodiscard]] bool track(std::string_view event, std::string_view value);
// Records a schema-declared versioned telemetry event after validating all fields and enforcing category consent.
[[nodiscard]] bool record_telemetry(const jage::schema::Type& type, const void* data, std::vector<jage::schema::Issue>* issues = nullptr);
[[nodiscard]] bool record_telemetry_json(std::string_view event_name, std::string_view payload_json, std::vector<jage::schema::Issue>* issues = nullptr);
template <typename T>
[[nodiscard]] bool record_telemetry(const T& event, std::vector<jage::schema::Issue>* issues = nullptr) {
    const jage::schema::Type* type = jage::schema::find_type(jage::core::fnv1a64(jage::schema::StructTraits<T>::name));
    if (type == nullptr) {
        if (issues != nullptr) issues->push_back(jage::schema::Issue{std::string(jage::schema::StructTraits<T>::name), {}, "unregistered telemetry event type", true});
        return false;
    }
    return record_telemetry(*type, &event, issues);
}
void flush();

// Built-in versioned telemetry event recording a completed framework session summary (manual 51).
struct SessionTelemetry {
    std::uint32_t duration_seconds = 0;
    bool clean_exit = true;
    std::uint32_t crash_count = 0;
};

struct Bundle {
    std::string log, output, settings, saves;
};
[[nodiscard]] std::string support_bundle(const Bundle& options);
[[nodiscard]] bool player_log_available();

}  // namespace jage::framework

JAGE_SCHEMA_TRAITS_NAMED(jage::framework::SessionTelemetry, "SessionTelemetry");
