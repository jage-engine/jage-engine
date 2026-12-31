// The save record reader: parse_record_text, then migrate_record through the registered schema versions.
#include <string>

#include "fuzz.hpp"
#include "persist_records.hpp"
#include "jage/persist/records.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::persist::EntityRecord record;
    std::string error;
    if (!jage::persist::parse_record_text(jage::fuzz::text_of(input), record, error)) return 0;
    jage::persist::MigrationReport report;
    (void)jage::persist::migrate_record(record, report);
    (void)jage::persist::record_text(record);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    std::vector<jage::fuzz::Bytes> out;
    for (const std::string_view r : jage::fuzz::persist_seeds::kRecords) out.push_back(jage::fuzz::bytes_of(r));
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(persist_record, run, seeds);
