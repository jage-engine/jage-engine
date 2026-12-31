#pragma once
#include <string_view>

// Save record texts as engine/persist/tests/test_persist.cpp writes them, the seeds of the record, save and journal harnesses.
namespace jage::fuzz::persist_seeds {

inline constexpr std::string_view kRecords[] = {
    R"({"format":"jage-save","version":1,"key":"character/9","prefab":"harbour.ship","stable":"0","saved":0,"build":"","components":[{"type":"HarbourCargo","v":1,"value":{"tons":7,"gold":40}},{"type":"Transform","v":1,"value":{"position":[1,2,3]}}]})",
    R"({"format":"jage-save","version":1,"key":"k","prefab":"","stable":"12","saved":1700000000,"build":"b","components":[{"type":"HarbourCargo","v":2,"value":{"goods":[1,0,0,0],"gold":3,"crew":12}}]})",
    R"({"format":"jage-save","version":1,"key":"slot/manual/3/7","prefab":"","stable":"0","saved":0,"build":"","components":[{"type":"Transform","v":1,"value":{"position":[0,0,0],"rotation":[0,0,0,1],"scale":[1,1,1]}}]})",
};

}  // namespace jage::fuzz::persist_seeds
