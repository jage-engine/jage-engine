#pragma once
#include <cstdint>
#include <source_location>

namespace jage::test {

// Held by a test that makes a renderer or a graphics device refuse to start: a refused start fails every other test (manual 02).
// It fails its own test when nothing refused to start while it lived.
class StartRefusalExpected {
public:
    explicit StartRefusalExpected(std::source_location where = std::source_location::current());
    ~StartRefusalExpected();
    StartRefusalExpected(const StartRefusalExpected&) = delete;
    StartRefusalExpected& operator=(const StartRefusalExpected&) = delete;

private:
    std::source_location where_;
    std::uint64_t before_;
};

}  // namespace jage::test
