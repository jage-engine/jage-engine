#pragma once
#include <cstddef>
#include <cstdint>

namespace jage::schema {

// Tests only: the number of types the registry holds before it refuses a new one, at most its fixed 65,536.
void set_type_capacity_for_tests(std::size_t capacity) noexcept;
// Tests only: how long a blocking drain waits for open read scopes (0 restores 100 ms), and drains to refuse at once.
void set_drain_bound_for_tests(std::int64_t ns) noexcept;
void refuse_system_drains_for_tests(int skip, int count) noexcept;  // the next `skip` drains of system changes run, the `count` after them are refused
void refuse_drains_for_tests(int skip, int count) noexcept;  // the next `skip` drains of type changes run, the `count` after them are refused
void forget_owner_for_tests() noexcept;                         // the process as before any owner was recorded
[[nodiscard]] bool apply_pending_for_tests() noexcept;          // an owner's drain holds the gate now
[[nodiscard]] std::size_t reader_slots_in_use_for_tests() noexcept;

}  // namespace jage::schema
