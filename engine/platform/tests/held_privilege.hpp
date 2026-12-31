#pragma once
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace jage::platform::tests {

// A privilege the token holds, enabled while this lives and then put back from the state it had; `error` is 1300 when the token lacks it.
struct HeldPrivilege {
    HANDLE token = nullptr;
    TOKEN_PRIVILEGES previous{};
    DWORD error = ERROR_SUCCESS;
    bool adjusted = false;
    explicit HeldPrivilege(const wchar_t* name) {
        TOKEN_PRIVILEGES want{};
        want.PrivilegeCount = 1;
        want.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        if (::OpenProcessToken(::GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token) == 0 || ::LookupPrivilegeValueW(nullptr, name, &want.Privileges[0].Luid) == 0) {
            error = ::GetLastError();
            return;
        }
        DWORD size = static_cast<DWORD>(sizeof(previous));
        adjusted = ::AdjustTokenPrivileges(token, FALSE, &want, static_cast<DWORD>(sizeof(previous)), &previous, &size) != 0;
        error = ::GetLastError();
    }
    HeldPrivilege(const HeldPrivilege&) = delete;
    HeldPrivilege& operator=(const HeldPrivilege&) = delete;
    ~HeldPrivilege() {
        if (adjusted) (void)::AdjustTokenPrivileges(token, FALSE, &previous, 0, nullptr, nullptr);
        if (token != nullptr) ::CloseHandle(token);
    }
};

}  // namespace jage::platform::tests
#endif
