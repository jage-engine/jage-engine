// Text-to-speech on Windows through SAPI 5 (manual 04, "Text to speech"): ISpVoice on the speech thread, events through its Win32 event.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <sapi.h>

#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <string>
#include <utility>
#include <vector>

#include "../common/speech_internal.hpp"

namespace jage::platform::speech::detail {
namespace {

std::string narrow(const wchar_t* s) {
    if (s == nullptr || *s == 0) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<std::size_t>(n - 1), '\0');
    (void)::WideCharToMultiByte(CP_UTF8, 0, s, -1, out.data(), n, nullptr, nullptr);
    return out;
}

std::string hresult_text(const char* what, HRESULT hr) {
    char buf[96];
    std::snprintf(buf, sizeof buf, "%s failed with HRESULT 0x%08lX", what, static_cast<unsigned long>(hr));
    return buf;
}

// SPFEI of sapi.h, written out so the 64-bit shifts carry explicit types.
constexpr ULONGLONG event_bit(SPEVENTENUM e) noexcept { return ULONGLONG{1} << static_cast<unsigned>(e); }
constexpr ULONGLONG kInterest = event_bit(SPEI_START_INPUT_STREAM) | event_bit(SPEI_END_INPUT_STREAM) | event_bit(SPEI_WORD_BOUNDARY) |
                                event_bit(SPEI_RESERVED1) | event_bit(SPEI_RESERVED2);

template <class T>
void release(T*& p) noexcept {
    if (p != nullptr) p->Release();
    p = nullptr;
}

// The first LCID of a token's Language attribute ("409;9") as a BCP 47 name.
std::string language_of(ISpObjectToken* token) {
    ISpDataKey* attributes = nullptr;
    if (FAILED(token->OpenKey(L"Attributes", &attributes)) || attributes == nullptr) return {};
    wchar_t* value = nullptr;
    std::string out;
    if (SUCCEEDED(attributes->GetStringValue(L"Language", &value)) && value != nullptr) {
        const unsigned long lcid = std::wcstoul(value, nullptr, 16);
        wchar_t name[LOCALE_NAME_MAX_LENGTH] = {};
        if (lcid != 0 && ::LCIDToLocaleName(static_cast<LCID>(lcid), name, LOCALE_NAME_MAX_LENGTH, 0) > 0) out = narrow(name);
        ::CoTaskMemFree(value);
    }
    attributes->Release();
    return out;
}

void clear_event(SPEVENT& e) noexcept {
    switch (static_cast<SPEVENTLPARAMTYPE>(e.elParamType)) {
    case SPET_LPARAM_IS_TOKEN: case SPET_LPARAM_IS_OBJECT:
        if (e.lParam != 0) reinterpret_cast<IUnknown*>(e.lParam)->Release();
        break;
    case SPET_LPARAM_IS_POINTER: case SPET_LPARAM_IS_STRING:
        if (e.lParam != 0) ::CoTaskMemFree(reinterpret_cast<void*>(e.lParam));
        break;
    default: break;
    }
    e.lParam = 0;
}

class SapiBackend final : public SystemBackend {
public:
    std::string_view name() const noexcept override { return "sapi"; }

    void open() override {
        generation_ = open_generation();
        const HRESULT init = ::CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        com_ = SUCCEEDED(init);
        if (!com_ && init != RPC_E_CHANGED_MODE) {
            report_unavailable(hresult_text("CoInitializeEx", init));
            return;
        }
        HRESULT hr = ::CoCreateInstance(__uuidof(SpVoice), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&voice_));
        if (FAILED(hr) || voice_ == nullptr) {
            report_unavailable(hresult_text("CoCreateInstance(SpVoice)", hr));
            return;
        }
        hr = voice_->SetInterest(kInterest, kInterest);
        if (SUCCEEDED(hr)) hr = voice_->SetNotifyWin32Event();
        event_ = SUCCEEDED(hr) ? voice_->GetNotifyEventHandle() : nullptr;
        if (event_ == nullptr || event_ == INVALID_HANDLE_VALUE || !arm()) {
            event_ = nullptr;
            report_unavailable(hresult_text("ISpVoice event notification", FAILED(hr) ? hr : E_HANDLE));
            return;
        }
        std::vector<Voice> list;
        ISpObjectTokenCategory* category = nullptr;
        IEnumSpObjectTokens* tokens = nullptr;
        hr = ::CoCreateInstance(__uuidof(SpObjectTokenCategory), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&category));
        if (SUCCEEDED(hr)) hr = category->SetId(SPCAT_VOICES, FALSE);
        if (SUCCEEDED(hr)) hr = category->EnumTokens(nullptr, nullptr, &tokens);
        if (SUCCEEDED(hr) && tokens != nullptr) {
            ISpObjectToken* token = nullptr;
            ULONG fetched = 0;
            while (tokens->Next(1, &token, &fetched) == S_OK && fetched == 1 && token != nullptr) {
                Voice v;
                wchar_t* text = nullptr;
                if (SUCCEEDED(token->GetId(&text)) && text != nullptr) {
                    v.id = narrow(text);
                    ::CoTaskMemFree(text);
                }
                text = nullptr;
                if (SUCCEEDED(token->GetStringValue(nullptr, &text)) && text != nullptr) {
                    v.name = narrow(text);
                    ::CoTaskMemFree(text);
                }
                v.language = language_of(token);
                v.quality = VoiceQuality::Default;
                if (v.id.empty()) {
                    token->Release();
                } else {
                    list.push_back(v);
                    tokens_.emplace_back(std::move(v.id), token);
                }
                token = nullptr;
            }
        }
        release(tokens);
        release(category);
        if (list.empty()) {
            report_unavailable(FAILED(hr) ? hresult_text("enumerating the SAPI voices", hr) : std::string("SAPI lists no installed voice"));
            return;
        }
        Capabilities caps;
        caps.word_events = true;
        caps.pause = PauseKind::InPlace;
        report_ready(caps, std::move(list));
    }

    void start(const Request& r) override {
        ISpObjectToken* token = nullptr;
        for (const auto& [id, t] : tokens_)
            if (id == r.voice) token = t;
        HRESULT hr = voice_->SetVoice(token);
        if (SUCCEEDED(hr)) hr = voice_->SetRate(sapi_rate(r.rate));
        if (SUCCEEDED(hr)) hr = voice_->SetVolume(static_cast<USHORT>(sapi_volume(r.volume)));
        if (FAILED(hr)) {
            report_failed(r.id, Failure::System, hresult_text("ISpVoice settings", hr));
            return;
        }
        text_ = sapi_text(r.text, sapi_pitch(r.pitch));
        ULONG stream = 0;
        hr = voice_->Speak(reinterpret_cast<const wchar_t*>(text_.xml.c_str()), static_cast<DWORD>(SPF_ASYNC | SPF_IS_XML | SPF_PARSE_SAPI), &stream);
        if (FAILED(hr)) {
            report_failed(r.id, Failure::System, hresult_text("ISpVoice::Speak", hr));
            return;
        }
        id_ = r.id;
        stream_ = stream;
    }

    void stop() override {
        id_ = 0;
        stream_ = 0;
        if (voice_ == nullptr) return;
        (void)voice_->Speak(nullptr, static_cast<DWORD>(SPF_ASYNC | SPF_PURGEBEFORESPEAK), nullptr);
        if (paused_) (void)voice_->Resume();
        paused_ = false;
    }

    bool pause() override {
        if (paused_ || voice_ == nullptr || FAILED(voice_->Pause())) return false;
        paused_ = true;
        return true;
    }

    bool resume() override {
        if (!paused_ || voice_ == nullptr || FAILED(voice_->Resume())) return false;
        paused_ = false;
        return true;
    }

    // After report_wake: the wait ended once; the event is reset before the queue drains, so a later one arms the wait again.
    void pump() override {
        if (voice_ == nullptr) return;
        disarm(false);
        (void)::ResetEvent(event_);
        SPEVENT e{};
        ULONG fetched = 0;
        HRESULT hr = S_OK;
        while ((hr = voice_->GetEvents(1, &e, &fetched)) == S_OK && fetched == 1) {
            if (id_ != 0 && e.ulStreamNum == stream_) {
                switch (static_cast<SPEVENTENUM>(e.eEventId)) {
                case SPEI_START_INPUT_STREAM: report_started(id_); break;
                case SPEI_WORD_BOUNDARY: {
                    const auto at = static_cast<std::uint32_t>(e.lParam), length = static_cast<std::uint32_t>(e.wParam);
                    const std::uint32_t first = sapi_source_unit(text_, at), last = sapi_source_unit(text_, at + length);
                    report_word16(id_, first, last > first ? last - first : 0);
                    break;
                }
                case SPEI_END_INPUT_STREAM:
                    report_finished(id_);
                    id_ = 0;
                    stream_ = 0;
                    break;
                default: break;
                }
            }
            clear_event(e);
            fetched = 0;
        }
        // a COM call that fails, or a wait that cannot be armed again, ends the service: the speech thread reopens it once
        if (FAILED(hr)) {
            report_unavailable(hresult_text("ISpVoice::GetEvents", hr));
            return;
        }
        if (!arm()) report_unavailable(hresult_text("RegisterWaitForSingleObject", HRESULT_FROM_WIN32(::GetLastError())));
    }

    void close() override {
        disarm(true);
        if (voice_ != nullptr) {
            (void)voice_->Speak(nullptr, static_cast<DWORD>(SPF_ASYNC | SPF_PURGEBEFORESPEAK), nullptr);
            if (paused_) (void)voice_->Resume();
        }
        for (auto& entry : tokens_) release(entry.second);
        tokens_.clear();
        release(voice_);
        event_ = nullptr;
        id_ = 0;
        stream_ = 0;
        paused_ = false;
        if (com_) ::CoUninitialize();
        com_ = false;
    }

private:
    // The thread pool waits once on the voice's event and asks the speech thread to pump (RegisterWaitForSingleObject).
    bool arm() {
        return ::RegisterWaitForSingleObject(&wait_, event_, &SapiBackend::signalled, reinterpret_cast<void*>(static_cast<std::uintptr_t>(generation_)), INFINITE, WT_EXECUTEONLYONCE) != 0;
    }
    static void CALLBACK signalled(void* generation, BOOLEAN) { report_wake(static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(generation))); }
    // A one-shot wait is unregistered after it ran; `all` also waits for a callback still running (close).
    void disarm(bool all) {
        if (wait_ == nullptr) return;
        (void)::UnregisterWaitEx(wait_, all ? INVALID_HANDLE_VALUE : nullptr);
        wait_ = nullptr;
    }

    HANDLE wait_ = nullptr;
    std::uint64_t generation_ = 0;
    bool com_ = false, paused_ = false;
    ISpVoice* voice_ = nullptr;
    HANDLE event_ = nullptr;  // owned by the voice
    std::vector<std::pair<std::string, ISpObjectToken*>> tokens_;
    SapiText text_;
    UtteranceId id_ = 0;
    ULONG stream_ = 0;
};

}  // namespace

std::unique_ptr<SystemBackend> make_builtin_backend() { return std::make_unique<SapiBackend>(); }
std::string_view builtin_backend_name() noexcept { return "sapi"; }
std::string_view builtin_missing_reason() noexcept { return ""; }
bool main_thread_slice(double) { return false; }

}  // namespace jage::platform::speech::detail
