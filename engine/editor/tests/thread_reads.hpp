#pragma once

#include <cstddef>

#include "jage/core/profiler.hpp"

namespace jage::editor::test {
// What this thread reads of the project while `work` runs.
struct ThreadReads {
    std::size_t documents = 0, files = 0, folders = 0;
    void operator+=(const ThreadReads& o) { documents += o.documents; files += o.files; folders += o.folders; }
    [[nodiscard]] bool none() const { return documents + files + folders == 0; }
};
template <class Work>
ThreadReads thread_reads(const Work& work) {
    core::reset();
    { JAGE_PROFILE_ZONE("test.reads", "test"); work(); }
    const auto shot = core::capture();
    ThreadReads out;
    for (const auto& t : shot.zones) if (t.name == "test.reads") for (const auto& z : shot.zones) {
        if (z.thread != t.thread || z.start < t.start || z.end > t.end) continue;
        if (z.name == "scene.load") ++out.documents;
        if (z.name == "file.read" || z.name == "file.map") ++out.files;
        if (z.name == "file.list") ++out.folders;
    }
    return out;
}
}  // namespace jage::editor::test
