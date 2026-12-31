#include "fuzz.hpp"
#include "jage/roads/line.hpp"

namespace {
int run(std::span<const std::uint8_t> input) {
    using namespace jage::roads;
    const std::string_view text(reinterpret_cast<const char*>(input.data()),input.size());
    Problems problems;
    Document d;
    if (read(text,d,problems)) {
        const auto bytes = write(d);
        Document copy;
        read(bytes,copy,problems);
        (void)build_lines(d,{},[](XZ p) { return p.x * 0.01; },problems);
        (void)check(d,problems);
        reconcile(d,{},problems);
    }
    Kind k;
    if (read_kind(text,k,problems)) (void)write_kind(k);
    return 0;
}

std::vector<jage::fuzz::Bytes> seeds() {
    using jage::fuzz::bytes_of;
    return {bytes_of(R"({"format":"jage-network","version":1,"ways":[{"id":"w","kind":"lane","from":null,"to":null,"points":[{"id":"a","at":[0,0]},{"id":"b","at":[5,3]}]}]})"),
            bytes_of(R"({"format":"jage-network","version":1,"ways":[{"id":"w","kind":"lane","from":null,"to":{"model":"m","edge":"rim"},"points":[{"id":"a","at":[0,0]},{"id":"b","at":[8,0]}]}],
"stretches":[{"id":"s","on":"w","from":"a","to":"b","kerb":{"side":"left","height":0}}],"crossings":[{"id":"x","line":[[4,4],[4,-4]],"cut":false}],
"things":[{"id":"t","at":[1,1],"group":"g","shape":{"line":[[0,0],[1,1],[0,2]]}}]})"),
            bytes_of(R"({"format":"jage-network","version":2})"),
            bytes_of(jage::roads::write_kind(jage::roads::ready_kinds().front()))};
}
}  // namespace

JAGE_FUZZ_HARNESS(roads, run, seeds);
