#pragma once
// The two Apple systems apart: JAGE_OS_MACOS and JAGE_OS_IOS are 1 on theirs and 0 everywhere else (manual 01, "iOS").
// JAGE_OS_CATALYST is 1 in the iOS build that runs on a Mac (Mac Catalyst), where JAGE_OS_IOS is 1 too.
#if defined(__APPLE__)
#include <TargetConditionals.h>
#if TARGET_OS_OSX
#define JAGE_OS_MACOS 1
#define JAGE_OS_IOS 0
#define JAGE_OS_CATALYST 0
#elif TARGET_OS_IOS
#define JAGE_OS_MACOS 0
#define JAGE_OS_IOS 1
#if TARGET_OS_MACCATALYST
#define JAGE_OS_CATALYST 1
#else
#define JAGE_OS_CATALYST 0
#endif
#else
#error "JAGE builds for the Apple systems macOS and iOS"
#endif
#else
#define JAGE_OS_MACOS 0
#define JAGE_OS_IOS 0
#define JAGE_OS_CATALYST 0
#endif
