#pragma once

// JAGE code neither throws nor needs exceptions; catches live only at boundaries under JAGE_HAS_EXCEPTIONS (manual 02, "Errors").
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
#define JAGE_HAS_EXCEPTIONS 1
#else
#define JAGE_HAS_EXCEPTIONS 0
#endif
