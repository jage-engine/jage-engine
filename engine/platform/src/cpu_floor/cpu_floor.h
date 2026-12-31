#pragma once
// The CPU floor's check (cpu_floor.c): the exit code on an older CPU, the features this CPU lacks (a bit each), the checks run so far.
#define JAGE_CPU_FLOOR_EXIT_CODE 86
#ifdef __cplusplus
extern "C" {
#endif
unsigned jage_cpu_floor_missing(void);
unsigned jage_cpu_floor_checks(void);
#ifdef __cplusplus
}
#endif
