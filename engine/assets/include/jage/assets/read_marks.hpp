// The files something was read from, to ask later without a read whether it still holds.
#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "jage/assets/assets.hpp"
#include "jage/platform/file.hpp"

namespace jage::assets {

class ReadMarks {
public:
    ReadMarks();             // before the first read
    void add(std::string path);  // a file read since then, or read next
    // Every file is what it was before the first read; false too where its times cannot show that (platform::read_holds).
    [[nodiscard]] bool hold() const;

private:
    std::int64_t seen_ns_;
    std::vector<std::pair<std::string, platform::FileIdentity>> files_;
    bool whole_ = true;
};

// What the last import made of the asset an id names, one of a model's among them, as text to compare; empty while none is there.
[[nodiscard]] std::string import_mark(const Database& db, AssetId id);

}  // namespace jage::assets
