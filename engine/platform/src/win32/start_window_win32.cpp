// The start window over Win32: its thread makes it and reads its messages, so the system never greys it out while the program loads (manual 04, "Start window").
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <cstddef>
#include <string>

#include "../common/start_window.hpp"

namespace jage::platform::start_window {
namespace {

constexpr wchar_t kClass[] = L"JageStartWindow";

class Win32Surface final : public Surface {
public:
    explicit Win32Surface(const StartWindowDesc& desc) : on_screen_of_(desc.on_screen_of), at_{desc.x, desc.y}, woken_(::CreateEventW(nullptr, FALSE, FALSE, nullptr)) {
        const int length = ::MultiByteToWideChar(CP_UTF8, 0, desc.title.data(), static_cast<int>(desc.title.size()), nullptr, 0);
        title_.resize(static_cast<std::size_t>(length > 0 ? length : 0));
        if (length > 0) (void)::MultiByteToWideChar(CP_UTF8, 0, desc.title.data(), static_cast<int>(desc.title.size()), title_.data(), length);
    }
    ~Win32Surface() override { if (woken_ != nullptr) (void)::CloseHandle(woken_); }

    bool place(std::uint32_t& width, std::uint32_t& height, float& scale) override {
        if (woken_ == nullptr) return false;
        const HMONITOR monitor = ::MonitorFromPoint(on_screen_of_ ? at_ : POINT{0, 0}, MONITOR_DEFAULTTOPRIMARY);
        MONITORINFO info{};
        info.cbSize = sizeof(info);
        if (::GetMonitorInfoW(monitor, &info) == FALSE) return false;
        WNDCLASSW kind{};
        kind.lpfnWndProc = &Win32Surface::proc;
        kind.hInstance = ::GetModuleHandleW(nullptr);
        kind.hIcon = ::LoadIconW(kind.hInstance, MAKEINTRESOURCEW(1));
        kind.hCursor = ::LoadCursorW(nullptr, MAKEINTRESOURCEW(32650));  // IDC_APPSTARTING, which is a narrow string without UNICODE
        kind.lpszClassName = kClass;
        (void)::RegisterClassW(&kind);  // it stays registered for a second start window of the process
        // first a point on the screen it belongs to, which gives it that screen's scale
        const HWND made = ::CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kClass, title_.c_str(), WS_POPUP, info.rcWork.left, info.rcWork.top, 1, 1, nullptr, nullptr, kind.hInstance, nullptr);
        if (made == nullptr) return false;
        (void)::SetWindowLongPtrW(made, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        window_.store(made, std::memory_order_release);
        const int dpi = static_cast<int>(::GetDpiForWindow(made));
        width_ = ::MulDiv(static_cast<int>(width), dpi, 96);
        height_ = ::MulDiv(static_cast<int>(height), dpi, 96);
        left_ = info.rcWork.left + (info.rcWork.right - info.rcWork.left - width_) / 2;
        top_ = info.rcWork.top + (info.rcWork.bottom - info.rcWork.top - height_) / 2;
        width = static_cast<std::uint32_t>(width_);
        height = static_cast<std::uint32_t>(height_);
        scale = static_cast<float>(dpi) / 96.0f;
        return true;
    }

    bool show(const std::vector<std::uint8_t>& rgba) override {
        picture_.resize(rgba.size());
        take(rgba, 0, rgba.size());
        // in front without the keyboard: topmost for a moment, since a program in the background may not ask for the front itself
        constexpr UINT kStill = SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE;
        if (::SetWindowPos(window_, HWND_TOPMOST, left_, top_, width_, height_, SWP_NOACTIVATE | SWP_SHOWWINDOW) == FALSE) return false;
        (void)::SetWindowPos(window_, HWND_NOTOPMOST, 0, 0, 0, 0, kStill);
        (void)::UpdateWindow(window_);
        return true;
    }

    void rows(const std::vector<std::uint8_t>& rgba, std::uint32_t first, std::uint32_t count) override {
        const std::size_t stride = static_cast<std::size_t>(width_) * 4;
        take(rgba, stride * first, stride * (std::size_t{first} + count));
        const RECT changed{0, static_cast<LONG>(first), width_, static_cast<LONG>(first + count)};
        (void)::InvalidateRect(window_, &changed, FALSE);
        (void)::UpdateWindow(window_);
    }

    // from another thread: the request is queued and nobody waits for it
    void raise(const NativeSurface&) override {
        if (const HWND window = window_.load(std::memory_order_acquire); window != nullptr) (void)::PostMessageW(window, kRaise, 0, 0);
    }

    void take_down() override {
        if (const HWND window = window_.exchange(nullptr); window != nullptr) (void)::DestroyWindow(window);
    }

    void wait(std::unique_lock<std::mutex>& lock, std::condition_variable&) override {
        lock.unlock();
        (void)::MsgWaitForMultipleObjectsEx(1, &woken_, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        for (MSG message{}; ::PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE) != 0;) (void)::DispatchMessageW(&message);
        lock.lock();
    }
    void wake(std::condition_variable&) noexcept override { (void)::SetEvent(woken_); }

private:
    static constexpr UINT kRaise = WM_APP + 1;

    // GDI reads blue first
    void take(const std::vector<std::uint8_t>& rgba, std::size_t from, std::size_t to) {
        for (std::size_t i = from; i + 3 < to; i += 4) {
            picture_[i] = rgba[i + 2];
            picture_[i + 1] = rgba[i + 1];
            picture_[i + 2] = rgba[i];
            picture_[i + 3] = 255;
        }
    }

    void paint() {
        PAINTSTRUCT asked{};
        const HDC dc = ::BeginPaint(window_, &asked);
        if (dc != nullptr && !picture_.empty()) {
            BITMAPINFO info{};
            info.bmiHeader.biSize = sizeof(info.bmiHeader);
            info.bmiHeader.biWidth = width_;
            info.bmiHeader.biHeight = -height_;  // rows top-down
            info.bmiHeader.biPlanes = 1;
            info.bmiHeader.biBitCount = 32;
            info.bmiHeader.biCompression = BI_RGB;
            (void)::SetDIBitsToDevice(dc, 0, 0, static_cast<DWORD>(width_), static_cast<DWORD>(height_), 0, 0, 0, static_cast<UINT>(height_), picture_.data(), &info, DIB_RGB_COLORS);
        }
        (void)::EndPaint(window_, &asked);
    }

    static LRESULT CALLBACK proc(HWND window, UINT message, WPARAM w, LPARAM l) {
        Win32Surface* const self = reinterpret_cast<Win32Surface*>(::GetWindowLongPtrW(window, GWLP_USERDATA));
        switch (message) {
            case WM_PAINT:
                if (self == nullptr) break;
                self->paint();
                return 0;
            case WM_ERASEBKGND: return 1;
            case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
            case WM_CLOSE: return 0;  // it goes with the start, not by itself
            case kRaise:
                (void)::SetWindowPos(window, HWND_TOP, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
                return 0;
            default: break;
        }
        return ::DefWindowProcW(window, message, w, l);
    }

    bool on_screen_of_;
    POINT at_;
    HANDLE woken_;
    std::wstring title_;
    std::atomic<HWND> window_{nullptr};  // the other threads read it for `raise`
    int width_ = 0, height_ = 0, left_ = 0, top_ = 0;
    std::vector<std::uint8_t> picture_;  // blue, green, red, 255
};

}  // namespace

std::unique_ptr<Surface> make_surface(const StartWindowDesc& desc) {
    (void)::SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);  // as init() does, and before the first window
    // a service's session has no screen a person sees
    USEROBJECTFLAGS flags{};
    const HWINSTA station = ::GetProcessWindowStation();
    if (station == nullptr || ::GetUserObjectInformationW(station, UOI_FLAGS, &flags, sizeof(flags), nullptr) == FALSE || (flags.dwFlags & WSF_VISIBLE) == 0) return nullptr;
    return std::make_unique<Win32Surface>(desc);
}

}  // namespace jage::platform::start_window
