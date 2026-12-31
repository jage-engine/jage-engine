// The save slot reader: SaveSystem::decode on any bytes returns the payload and slot information or an error.
#include <string>

#include "fuzz.hpp"
#include "persist_records.hpp"
#include "jage/persist/records.hpp"
#include "jage/persist/saves.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::persist::SavePayload payload;
    jage::persist::SlotInfo info;
    std::string error;
    (void)jage::persist::SaveSystem::decode(jage::fuzz::text_of(input), payload, info, error);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    jage::persist::SavePayload payload;
    for (const std::string_view r : jage::fuzz::persist_seeds::kRecords) {
        jage::persist::EntityRecord record;
        std::string error;
        if (jage::persist::parse_record_text(r, record, error)) payload.entities.push_back(record);
    }
    jage::core::json::Value game;
    jage::core::json::ParseError perr;
    (void)jage::core::json::parse(R"({"quest":"harbour","flags":[1,2,3]})", game, perr);
    payload.game = game;
    payload.title = "Harbour";
    payload.trigger = "manual";
    payload.playtime = 61.5;
    return {jage::fuzz::bytes_of(jage::persist::SaveSystem::encode(payload, 2, "b1", 1700000000, 4)),
            jage::fuzz::bytes_of(jage::persist::SaveSystem::encode(jage::persist::SavePayload{}, 1, "", 0, 0))};
}

}  // namespace

JAGE_FUZZ_HARNESS(persist_save, run, seeds);
