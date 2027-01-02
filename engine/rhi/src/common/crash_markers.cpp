#include "crash_markers.hpp"

#include <cstdio>

namespace jage::rhi {

StoppedIn open_markers(const RecordedList& list, std::uint32_t stopped, std::size_t most) {
    StoppedIn out;
    const auto kept = static_cast<std::uint32_t>(list.operations.size());
    const std::uint32_t first = list.recorded > kept ? list.recorded - kept : 0;
    if (kept == 0 || stopped < first || stopped >= list.recorded) return out;
    std::vector<const std::string*> open;
    std::size_t next = 0;
    for (std::uint32_t op = first; op < list.recorded && (op <= stopped || out.after.size() < most); ++op) {
        const std::uint32_t kind = list.operations[op % kept];
        if (kind == kMarkerOpens) {
            while (next < list.names.size() && list.names[next].first < op) ++next;
            const std::string* name = next < list.names.size() && list.names[next].first == op ? &list.names[next].second : nullptr;
            open.push_back(name);
            if (op > stopped && name != nullptr) out.after.push_back(*name);
        }
        if (op == stopped) {
            for (std::size_t i = open.size(); i-- > 0;) if (open[i] != nullptr) out.at += (out.at.empty() ? "" : ", in ") + *open[i];
        }
        if (kind == kMarkerCloses && !open.empty()) open.pop_back();
    }
    return out;
}

std::vector<std::string> card_end_lines(CardEnd end, std::uint64_t address) {
    std::vector<std::string> out;
    switch (end) {
        case CardEnd::Hung: out.emplace_back("the card hung"); break;
        case CardEnd::Fault: out.emplace_back("the card faulted, not on a page"); break;
        case CardEnd::PageFault: out.emplace_back("the card faulted on a page it may not read or write"); break;
        case CardEnd::Untold: break;
    }
    if (address != 0) {
        char text[64];
        std::snprintf(text, sizeof text, "page fault at 0x%016llx", static_cast<unsigned long long>(address));
        out.emplace_back(text);
    } else if (end == CardEnd::PageFault) {
        out.emplace_back("page fault without an address: the driver gave none");
    } else if (end == CardEnd::Untold) {
        out.emplace_back("Windows does not say whether the card hung or faulted, and there is no address of a page fault");
    }
    return out;
}

}  // namespace jage::rhi
