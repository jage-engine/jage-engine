#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

#include "jage/rhi/rhi.hpp"

namespace jage::rhi {

// Mapped memory that copies read from: a page starts over once every lease on it is gone (manual 08, "Fills").
class StagingPages {
public:
    static constexpr std::uint64_t kPageAlign = 512;  // of a copy's source, by the devices' rules
    // `to` is written before the copy is handed on; `lease` holds the page until the copy ran.
    struct Range { BufferHandle buffer; std::uint64_t offset = 0; std::uint8_t* to = nullptr; std::shared_ptr<void> lease; };
    // Any thread, outside a backend's own locks. In a page that is there, or in a new one of `grow` bytes at least; none in `to` when neither gives it.
    [[nodiscard]] Range take(Device& device, std::uint64_t size, std::string_view name, std::uint64_t grow = kAuto);
    static constexpr std::uint64_t kAuto = ~std::uint64_t{0}, kNone = 0;
    [[nodiscard]] std::uint64_t next_page(std::uint64_t size) const;  // what `kAuto` makes: as large as all pages before it together, so there are few however much is on its way
    void trim(Device& device);        // once a frame: pages that stood idle for longer than they were in use go
    void drop_idle(Device& device);   // pages nothing lies in go now
    void clear(Device& device);       // every page, after the last copy
    [[nodiscard]] std::uint64_t bytes() const;

private:
    struct Page { BufferHandle buffer; std::uint8_t* mapped = nullptr; std::uint64_t size = 0, used = 0, first = 0, last = 0; std::atomic<std::uint32_t> users{0}; };
    [[nodiscard]] std::uint64_t next(std::uint64_t size) const;  // under the mutex
    mutable std::mutex mutex_;
    std::vector<std::unique_ptr<Page>> pages_;
    std::uint64_t held_ = 0;  // bytes of the pages
};

}  // namespace jage::rhi
