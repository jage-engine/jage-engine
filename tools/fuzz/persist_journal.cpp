// The override journal's stored and replicated edits: decode_edit on any bytes returns an edit or an error.
#include <string>

#include "fuzz.hpp"
#include "jage/persist/journal.hpp"

namespace {

int run(std::span<const std::uint8_t> input) {
    jage::persist::Edit edit;
    std::string error;
    if (jage::persist::decode_edit(jage::fuzz::text_of(input), edit, error)) (void)jage::persist::edit_json(edit);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    using jage::persist::EditKind;
    std::vector<jage::fuzz::Bytes> out;
    for (const EditKind kind : {EditKind::Set, EditKind::Remove, EditKind::Destroy, EditKind::Spawn, EditKind::Enable}) {
        jage::persist::Edit e;
        e.chunk = "harbour/0_0";
        e.sequence = 41;
        e.stable = 1234567;
        e.kind = kind;
        e.author = "gm@example";
        e.utc = 1700000000;
        jage::core::json::ParseError perr;
        if (kind == EditKind::Set || kind == EditKind::Remove) {
            e.component = "Transform";
            if (kind == EditKind::Set) {
                e.field = "position.y";
                (void)jage::core::json::parse("4.5", e.value, perr);
            }
        } else if (kind == EditKind::Spawn) {
            (void)jage::core::json::parse(R"({"components":{"Transform":{"position":[1,2,3]}}})", e.value, perr);
        } else if (kind == EditKind::Enable) {
            (void)jage::core::json::parse("false", e.value, perr);
        }
        out.push_back(jage::fuzz::bytes_of(jage::persist::encode_edit(e)));
    }
    return out;
}

}  // namespace

JAGE_FUZZ_HARNESS(persist_journal, run, seeds);
