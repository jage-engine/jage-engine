#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <uiautomation.h>
#include <new>
#include "jage/framework/accessibility.hpp"

namespace jage::framework {
namespace {
class Provider final : public IRawElementProviderSimple {
public:
    explicit Provider(HWND window) : window_(window) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (id != __uuidof(IUnknown) && id != __uuidof(IRawElementProviderSimple)) return E_NOINTERFACE;
        *out = static_cast<IRawElementProviderSimple*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return static_cast<ULONG>(InterlockedIncrement(&refs_)); }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto count = InterlockedDecrement(&refs_);
        if (!count) delete this;
        return static_cast<ULONG>(count);
    }
    HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* options) override {
        *options = ProviderOptions_ServerSideProvider;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** out) override {
        return UiaHostProviderFromHwnd(window_, out);
    }
    HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID, IUnknown** out) override {
        *out = nullptr;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID id, VARIANT* out) override {
        VariantInit(out);
        if (id == UIA_ControlTypePropertyId) {
            out->vt = VT_I4;
            out->lVal = UIA_WindowControlTypeId;
        }
        return S_OK;
    }
private:
    HWND window_;
    LONG refs_ = 1;
};
}  // namespace

bool reader_running() {
    return UiaClientsAreListening() != FALSE;
}

// Any UI Automation client listens, and Narrator sets no screen reader flag, so only a flagged reader counts.
bool reader_confirmed() {
    BOOL flagged = FALSE;
    return reader_running() && SystemParametersInfoW(SPI_GETSCREENREADER, 0, &flagged, 0) && flagged;
}

void announce(std::string_view text) {
    if (text.empty() || text.size() > INT_MAX || !UiaClientsAreListening()) return;
    const auto window = GetForegroundWindow();
    DWORD process = 0;
    if (!window || !GetWindowThreadProcessId(window, &process) || process != GetCurrentProcessId()) return;
    const int bytes = static_cast<int>(text.size());
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), bytes, nullptr, 0);
    if (!length) return;
    BSTR line = SysAllocStringLen(nullptr, static_cast<UINT>(length));
    BSTR activity = SysAllocString(L"Jage.Menu");
    if (line && activity && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), bytes, line, length)) {
        if (auto* provider = new (std::nothrow) Provider(window)) {
            UiaRaiseNotificationEvent(provider, NotificationKind_Other, NotificationProcessing_MostRecent, line, activity);
            provider->Release();
        }
    }
    SysFreeString(activity);
    SysFreeString(line);
}
}  // namespace jage::framework
