#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "jage/core/fp_strict.hpp"
#include "jage/core/json.hpp"

JAGE_FP_STRICT_BEGIN
namespace jage::framework {

struct TelemetryIssue {
    std::string event;
    std::string field;
    std::string message;
    bool error = true;
};

struct TelemetryFieldSpec {
    std::string name;
    std::string type;
    std::vector<std::string> values;
    bool has_min = false, has_max = false;
    double min_value = 0.0, max_value = 0.0;
    std::uint32_t max_length = 0;
};

struct TelemetryEventSpec {
    std::string name;
    std::string category;
    std::uint32_t version = 1;
    bool built_in = false;
    std::vector<TelemetryFieldSpec> fields;
};

struct TelemetrySchemaReport {
    bool ok = true;
    std::uint32_t schema_version = 1;
    std::string schema_source;
    std::vector<TelemetryEventSpec> events;
    std::vector<TelemetryIssue> issues;
    [[nodiscard]] jage::core::json::Value json() const;
    [[nodiscard]] std::string text() const;
};

struct TelemetryConsentReport {
    bool ok = true;
    bool framework_enabled = false;
    bool self_hosted_eu = false;
    bool configured = false;
    bool endpoint_valid = false;
    std::string safe_endpoint;
    bool api_key_configured = false;
    bool api_key_valid = true;
    bool controller_present = false;
    bool privacy_contact_present = false;
    int privacy_version = 1;
    int retention_days = 90;
    int flush_interval_seconds = 30;
    bool capture_errors = false;
    std::string policy_prefix;
    bool consent_file_present = false;
    bool consent_valid = false;
    bool policy_matches = false;
    bool answered = false;
    bool crashes = false;
    bool usage = false;
    std::string consented_at;
    bool unclean_exit_pending = false;
    std::uint64_t queued_items = 0;
    std::vector<TelemetryIssue> issues;
    [[nodiscard]] jage::core::json::Value json() const;
    [[nodiscard]] std::string text() const;
};

struct TelemetryQueueEntry {
    std::uint64_t index = 0;
    std::string id_prefix;
    std::string category;
    std::string name;
    std::string time;
    bool expired = false;
    bool consented = false;
    std::uint64_t bytes = 0;
    std::uint64_t property_count = 0;
    std::vector<std::string> property_keys;
    std::string fingerprint;
    std::uint64_t repeat_count = 0;
    std::uint64_t log_line_count = 0;
    bool has_stack_trace = false;
};

struct TelemetryQueueReport {
    static constexpr std::uint64_t kQueueBytesLimit = 65536;
    static constexpr std::uint64_t kQueueItemsLimit = 100;
    static constexpr std::uint64_t kBatchSizeLimit = 20;
    bool ok = true;
    bool exists = false;
    bool valid = false;
    bool policy_matches = true;
    int retention_days = 90;
    std::uint64_t item_count = 0;
    std::uint64_t event_count = 0;
    std::uint64_t crash_count = 0;
    std::uint64_t total_bytes = 0;
    std::uint64_t expired_count = 0;
    std::uint64_t unconsented_count = 0;
    std::uint64_t duplicate_id_count = 0;
    std::uint64_t malformed_count = 0;
    std::uint64_t report_queue_count = 0;
    std::uint64_t report_queue_bytes = 0;
    bool within_limits = true;
    std::vector<TelemetryQueueEntry> entries;
    std::vector<TelemetryIssue> issues;
    [[nodiscard]] jage::core::json::Value json() const;
    [[nodiscard]] std::string text() const;
};

[[nodiscard]] bool inspect_telemetry_schema(std::string_view project, std::string_view schema_file, std::string_view event_filter, TelemetrySchemaReport& out);
[[nodiscard]] bool inspect_telemetry_consent(std::string_view project, std::string_view data_dir, TelemetryConsentReport& out);
[[nodiscard]] bool inspect_telemetry_queue(std::string_view project, std::string_view data_dir, TelemetryQueueReport& out, std::int64_t now_epoch_sec = 0);

}  // namespace jage::framework
JAGE_FP_STRICT_END
