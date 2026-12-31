#include <cstdio>
#include <functional>

#include "jage/test/test.hpp"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

namespace jage::test {

bool as_standard_session(const std::function<void()>& fn) {
#if defined(_WIN32)
    HANDLE process = nullptr;
    if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &process) == 0) {
        std::printf("    as_standard_session: the process token cannot be opened (Windows error %lu)\n", ::GetLastError());
        return false;
    }
    alignas(SID) BYTE administrators[SECURITY_MAX_SID_SIZE] = {};
    DWORD bytes = sizeof(administrators);
    SID_AND_ATTRIBUTES drop{};
    drop.Sid = administrators;
    HANDLE restricted = nullptr;
    const bool made = ::CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, administrators, &bytes) != 0 &&
                      ::CreateRestrictedToken(process, 0, 1, &drop, 0, nullptr, 0, nullptr, &restricted) != 0;
    const DWORD made_error = made ? 0 : ::GetLastError();
    ::CloseHandle(process);
    if (!made) {
        std::printf("    as_standard_session: no token without Administrators (Windows error %lu)\n", made_error);
        return false;
    }
    const bool taken = ::ImpersonateLoggedOnUser(restricted) != 0;
    const DWORD taken_error = taken ? 0 : ::GetLastError();
    // an identification-level token opens no file, so the thread must hold one of impersonation level
    SECURITY_IMPERSONATION_LEVEL level = SecurityAnonymous;
    HANDLE thread = nullptr;
    DWORD size = 0;
    BOOL member = TRUE;
    if (taken && ::OpenThreadToken(::GetCurrentThread(), TOKEN_QUERY, TRUE, &thread) != 0) {
        if (::GetTokenInformation(thread, TokenImpersonationLevel, &level, sizeof(level), &size) == 0) level = SecurityAnonymous;
        if (::CheckTokenMembership(thread, administrators, &member) == 0) member = TRUE;
        ::CloseHandle(thread);
    }
    const bool standard = taken && level >= SecurityImpersonation && member == FALSE;
    if (standard) fn();
    const bool reverted = !taken || ::RevertToSelf() != 0;
    ::CloseHandle(restricted);
    if (!taken) std::printf("    as_standard_session: the token without Administrators cannot be taken (Windows error %lu)\n", taken_error);
    else if (!standard) std::printf("    as_standard_session: the thread's token is not a standard session's (impersonation level %d, Administrators enabled %d)\n", static_cast<int>(level), member != FALSE ? 1 : 0);
    if (!reverted) std::printf("    as_standard_session: the thread keeps the restricted token (Windows error %lu)\n", ::GetLastError());
    return standard && reverted;
#else
    (void)fn;
    return false;
#endif
}

}  // namespace jage::test
