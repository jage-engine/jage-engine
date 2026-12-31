#pragma once

// JAGE_LIFETIMEBOUND: the result points into this parameter, or, after a member function's qualifiers, into *this (manual 02, "Views into temporaries").
#if defined(__clang__) && __has_cpp_attribute(clang::lifetimebound)
#define JAGE_LIFETIMEBOUND [[clang::lifetimebound]]
#elif defined(_MSC_VER) && __has_cpp_attribute(msvc::lifetimebound)
#define JAGE_LIFETIMEBOUND [[msvc::lifetimebound]]
#else
#define JAGE_LIFETIMEBOUND
#endif
