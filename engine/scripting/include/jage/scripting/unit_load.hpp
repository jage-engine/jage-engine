// The load of a game's units, which may join a server before the whole game is known (manual 27, "Protocol version").
#pragma once

namespace jage::scripting {

// While one lives, this thread loads a game's units: their types and the game's code are complete at the end of the outermost one.
class UnitLoad {
public:
    UnitLoad() noexcept;
    ~UnitLoad();
    UnitLoad(const UnitLoad&) = delete;
    UnitLoad& operator=(const UnitLoad&) = delete;
};
// Calls fn(self) once at the end of the load this thread is in; false, and never called, when it is in none.
[[nodiscard]] bool after_unit_load(void (*fn)(void*), void* self);
void forget_after_unit_load(const void* self) noexcept;

}  // namespace jage::scripting
