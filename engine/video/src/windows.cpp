#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#include "mp4.hpp"
#include "jage/core/diagnostics.hpp"
#include "jage/platform/file.hpp"
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdlib>

namespace jage::video {
namespace {
using Microsoft::WRL::ComPtr;
constexpr DWORD videoStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
constexpr DWORD audioStream = static_cast<DWORD>(MF_SOURCE_READER_FIRST_AUDIO_STREAM);
// Media Foundation is an optional part of Windows: its libraries load at the first movie, never with the process.
struct Media {
    decltype(&::MFStartup) startup = nullptr;
    decltype(&::MFShutdown) shutdown = nullptr;
    decltype(&::MFCreateAttributes) attributes = nullptr;
    decltype(&::MFCreateMediaType) media_type = nullptr;
    decltype(&::MFCreateSourceReaderFromURL) reader = nullptr;
    decltype(&::MFCreateMFByteStreamOnStream) stream = nullptr;
    decltype(&::MFCreateSourceReaderFromByteStream) stream_reader = nullptr;
    template <class F>
    static void find(HMODULE library, const char* name, F& out) {
        if (library != nullptr) out = reinterpret_cast<F>(reinterpret_cast<void*>(::GetProcAddress(library, name)));
    }
    Media() {
        HMODULE base = ::LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        HMODULE source = base != nullptr ? ::LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32) : nullptr;
        find(base, "MFStartup", startup);
        find(base, "MFShutdown", shutdown);
        find(base, "MFCreateAttributes", attributes);
        find(base, "MFCreateMediaType", media_type);
        find(source, "MFCreateSourceReaderFromURL", reader);
        find(base, "MFCreateMFByteStreamOnStream", stream);
        find(source, "MFCreateSourceReaderFromByteStream", stream_reader);
    }
    [[nodiscard]] bool found() const noexcept { return startup && shutdown && attributes && media_type && reader && stream && stream_reader; }
};
const Media& media() {
    static const Media loaded;
    return loaded;
}
// The movie with its edit lists read as free space: some versions of Media Foundation apply them, most do not, and this decoder does.
class Unedited final : public IStream {
    std::atomic<ULONG> uses_{1};
    jage::platform::MappedFile file_;
    std::vector<std::size_t> lists_;
    std::size_t at_ = 0;
public:
    Unedited(jage::platform::MappedFile&& file, std::vector<std::size_t>&& lists) : file_(std::move(file)), lists_(std::move(lists)) {}
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID id, void** out) override {
        if (out == nullptr) return E_POINTER;
        const bool known = id == __uuidof(IUnknown) || id == __uuidof(ISequentialStream) || id == __uuidof(IStream);
        *out = known ? static_cast<IStream*>(this) : nullptr;
        if (known) AddRef();
        return known ? S_OK : E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++uses_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = --uses_;
        if (left == 0) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE Read(void* to, ULONG size, ULONG* read) override {
        const auto bytes = file_.bytes();
        const auto from = std::min(at_, bytes.size()), count = std::min<std::size_t>(size, bytes.size() - from);
        auto* out = static_cast<std::uint8_t*>(to);
        std::memcpy(out, bytes.data() + from, count);
        for (const auto list : lists_)
            for (std::size_t i = 0; i < 4; ++i)
                if (list + i >= from && list + i < from + count) out[list + i - from] = static_cast<std::uint8_t>("free"[i]);
        at_ = from + count;
        if (read != nullptr) *read = static_cast<ULONG>(count);
        return count == size ? S_OK : S_FALSE;
    }
    HRESULT STDMETHODCALLTYPE Seek(LARGE_INTEGER move, DWORD origin, ULARGE_INTEGER* now) override {
        if (origin > STREAM_SEEK_END) return STG_E_INVALIDFUNCTION;
        const auto base = static_cast<LONGLONG>(origin == STREAM_SEEK_SET ? 0 : origin == STREAM_SEEK_CUR ? at_ : file_.bytes().size());
        if (move.QuadPart < -base || move.QuadPart > MAXLONGLONG - base) return STG_E_INVALIDFUNCTION;
        at_ = static_cast<std::size_t>(base + move.QuadPart);
        if (now != nullptr) now->QuadPart = at_;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Stat(STATSTG* out, DWORD) override {
        if (out == nullptr) return STG_E_INVALIDPOINTER;
        *out = {};
        out->type = STGTY_STREAM;
        out->cbSize.QuadPart = file_.bytes().size();
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Write(const void*, ULONG, ULONG*) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE SetSize(ULARGE_INTEGER) override { return STG_E_ACCESSDENIED; }
    HRESULT STDMETHODCALLTYPE CopyTo(IStream*, ULARGE_INTEGER, ULARGE_INTEGER*, ULARGE_INTEGER*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Commit(DWORD) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Revert() override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE LockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
    HRESULT STDMETHODCALLTYPE UnlockRegion(ULARGE_INTEGER, ULARGE_INTEGER, DWORD) override { return STG_E_INVALIDFUNCTION; }
    HRESULT STDMETHODCALLTYPE Clone(IStream**) override { return E_NOTIMPL; }
};
class Windows final : public Decoder {
    bool com_ = false, media_ = false;
    ComPtr<IMFSourceReader> reader_;
    Info info_;
    TrackEdit picture_;
    LONG stride_ = 0;
    UINT32 rows_ = 0, left_ = 0, top_ = 0;  // of the decoded buffer, whose size may exceed the picture's
    bool read_from(jage::platform::MappedFile&& file, const wchar_t* name, IMFAttributes* attrs) {
        auto lists = edit_lists(file.bytes());
        if (lists.empty()) return SUCCEEDED(media().reader(name, attrs, &reader_));
        ComPtr<IStream> stream;
        stream.Attach(new Unedited(std::move(file), std::move(lists)));
        ComPtr<IMFByteStream> bytes;
        ComPtr<IMFAttributes> form;
        return SUCCEEDED(media().stream(stream.Get(), &bytes)) && SUCCEEDED(bytes.As(&form)) &&
            SUCCEEDED(form->SetString(MF_BYTESTREAM_CONTENT_TYPE, L"video/mp4")) && SUCCEEDED(media().stream_reader(bytes.Get(), attrs, &reader_));
    }
    bool select(DWORD stream, const GUID& major, const GUID& sub, ComPtr<IMFMediaType>& type) {
        ComPtr<IMFMediaType> request;
        return SUCCEEDED(reader_->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE)) &&
            SUCCEEDED(reader_->SetStreamSelection(stream, TRUE)) && SUCCEEDED(media().media_type(&request)) &&
            SUCCEEDED(request->SetGUID(MF_MT_MAJOR_TYPE, major)) && SUCCEEDED(request->SetGUID(MF_MT_SUBTYPE, sub)) &&
            SUCCEEDED(reader_->SetCurrentMediaType(stream, nullptr, request.Get())) && SUCCEEDED(reader_->GetCurrentMediaType(stream, &type));
    }
    // A height that is no multiple of 16 decodes into a taller buffer, which the decoder may announce with the first picture.
    bool picture_form() {
        ComPtr<IMFMediaType> type;
        UINT32 w = 0, h = 0, stride = 0;
        if (FAILED(reader_->GetCurrentMediaType(videoStream, &type)) || FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &w, &h)) || w > 8192 || h > 8192) return false;
        MFVideoArea area{};
        const bool cut = SUCCEEDED(type->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, reinterpret_cast<UINT8*>(&area), sizeof(area), nullptr));
        left_ = cut ? static_cast<UINT32>(std::max<int>(area.OffsetX.value, 0)) : 0;
        top_ = cut ? static_cast<UINT32>(std::max<int>(area.OffsetY.value, 0)) : 0;
        rows_ = h;
        stride_ = SUCCEEDED(type->GetUINT32(MF_MT_DEFAULT_STRIDE, &stride)) ? static_cast<LONG>(stride) : -static_cast<LONG>(w * 4);
        return left_ + info_.width <= w && top_ + info_.height <= h;
    }
    bool sample(DWORD stream, ComPtr<IMFMediaBuffer>& data, double& pts, bool& changed, std::string& error) {
        while (!stopped()) {
            DWORD flags = 0;
            LONGLONG time = 0;
            ComPtr<IMFSample> s;
            if (FAILED(reader_->ReadSample(stream, 0, nullptr, &flags, &time, &s)) || (flags & MF_SOURCE_READERF_ERROR)) break;
            changed = changed || (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) != 0;
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) return false;
            if (!s) continue;
            pts = static_cast<double>(time) / 1e7;
            if (SUCCEEDED(s->ConvertToContiguousBuffer(&data))) return true;
            break;
        }
        if (!stopped()) error = "Media Foundation sample read failed";
        return false;
    }
    static bool sound_form(IMFMediaType* type, UINT32& ch, UINT32& rate) {
        return SUCCEEDED(type->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch)) && ch >= 1 && ch <= 2 &&
            SUCCEEDED(type->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate)) && rate >= 8000 && rate <= 96000;
    }
    bool audio(jage::assets::AudioClip& pcm, const TrackEdit& edit, std::string& error) {
        ComPtr<IMFMediaType> type;
        UINT32 ch = 0, rate = 0;
        if (!select(audioStream, MFMediaType_Audio, MFAudioFormat_Float, type) || !sound_form(type.Get(), ch, rate)) return false;
        for (;;) {
            double pts = 0;
            bool changed = false;
            ComPtr<IMFMediaBuffer> data;
            if (!sample(audioStream, data, pts, changed, error)) return error.empty() && !stopped() && !pcm.samples.empty();
            if (changed) {
                // the codec's own rate and channels may come with its first packet, never later
                const UINT32 old_ch = ch, old_rate = rate;
                type.Reset();
                if (FAILED(reader_->GetCurrentMediaType(audioStream, &type)) || !sound_form(type.Get(), ch, rate) ||
                    (!pcm.samples.empty() && (ch != old_ch || rate != old_rate))) return false;
            }
            pcm.channels = static_cast<std::uint16_t>(ch);
            pcm.sample_rate = rate;
            BYTE* bytes = nullptr;
            DWORD length = 0;
            if (FAILED(data->Lock(&bytes, nullptr, &length))) return false;
            const bool valid = edit.write_sound(pcm, pts, Bytes{bytes, length});
            data->Unlock();
            if (!valid) return false;
        }
    }
public:
    ~Windows() override {
        reader_.Reset();
        if (media_) media().shutdown();
        if (com_) CoUninitialize();
    }
    bool open(const std::string& path, Info& info, jage::assets::AudioClip& pcm, std::string& error) override {
        if (!media().found()) { error = "this Windows has no Media Foundation (install its Media Feature Pack)"; return false; }
        error = "Media Foundation could not open movie";
        const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
        if (!n) return false;
        std::wstring name(static_cast<std::size_t>(n), L'\0');
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, name.data(), n) ||
            GetFileAttributesW(name.c_str()) == INVALID_FILE_ATTRIBUTES) return false;
        com_ = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        media_ = com_ && SUCCEEDED(media().startup(MF_VERSION, MFSTARTUP_FULL));
        ComPtr<IMFAttributes> attrs;
        jage::platform::MappedFile file;
        if (!media_ || !file.open(path)) return false;
        picture_ = picture_edit(file.bytes());
        auto sound = sound_edit(file.bytes());
        if (FAILED(media().attributes(&attrs, 1)) || FAILED(attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE)) ||
            !read_from(std::move(file), name.c_str(), attrs.Get())) return false;
        PROPVARIANT value{};
        if (FAILED(reader_->GetPresentationAttribute(static_cast<DWORD>(MF_SOURCE_READER_MEDIASOURCE), MF_PD_DURATION, &value))) return false;
        if (value.vt == VT_UI8) info_.duration = static_cast<double>(value.uhVal.QuadPart) / 1e7;
        PropVariantClear(&value);
        ComPtr<IMFMediaType> native;
        info_.sound = SUCCEEDED(reader_->GetNativeMediaType(audioStream, 0, &native));
        error.clear();
        if (!info_.sound) sound = {};
        if (!picture_.understood || !sound.understood)
            jage::core::emit(jage::core::Severity::Warning, "video", path + ": unsupported MP4 edit list, using packet times for the affected track");
        info_.duration = std::max({info_.duration, picture_.end, sound.end});
        if (info_.sound && !audio(pcm, sound, error)) { error = "Media Foundation could not decode sound"; return false; }
        ComPtr<IMFMediaType> type;
        UINT32 num = 0, den = 0;
        if (!select(videoStream, MFMediaType_Video, MFVideoFormat_RGB32, type) ||
            FAILED(MFGetAttributeSize(type.Get(), MF_MT_FRAME_SIZE, &info_.width, &info_.height)) ||
            FAILED(MFGetAttributeRatio(type.Get(), MF_MT_FRAME_RATE, &num, &den)) || !den) {
            error = "Media Foundation has no RGB video output";
            return false;
        }
        info_.fps = static_cast<double>(num) / den;
        if (!info_.valid()) { error = "invalid video dimensions or rate"; return false; }
        if (!picture_form()) { error = "Media Foundation names no picture layout"; return false; }
        info = info_;
        return seek(0, error);
    }
    bool seek(double seconds, std::string& error) override {
        PROPVARIANT pos{};
        pos.vt = VT_I8;
        pos.hVal.QuadPart = static_cast<LONGLONG>(std::max(0.0, picture_.media_time(seconds)) * 1e7);
        if (SUCCEEDED(reader_->SetCurrentPosition(GUID_NULL, pos))) return true;
        error = "Media Foundation seek failed";
        return false;
    }
    bool read(Frame& out, std::string& error) override {
        ComPtr<IMFMediaBuffer> data;
        bool changed = false;
        for (;;) {
            if (!sample(videoStream, data, out.pts, changed, error)) return false;
            if (out.pts + 1e-7 >= picture_.skip) break;
            data.Reset();
        }
        out.pts = std::max(picture_.delay, picture_.movie_time(out.pts));
        if (picture_.end > 0 && out.pts >= picture_.end) return false;
        if (changed && !picture_form()) { error = "the video's size changes"; return false; }
        const auto w = info_.width, h = info_.height;
        const auto pitch = static_cast<std::size_t>(std::abs(static_cast<std::int64_t>(stride_)));
        BYTE* bytes = nullptr;
        DWORD size = 0;
        if (FAILED(data->Lock(&bytes, nullptr, &size))) { error = "cannot map video"; return false; }
        const bool ok = pitch >= (left_ + w) * 4 && pitch <= size / rows_;
        if (ok) {
            out.rgba.resize(w*h*4);
            auto* dst = out.rgba.data();
            for (unsigned y = 0; y < h; ++y) {
                const auto* src = bytes + pitch * (stride_ < 0 ? rows_ - 1 - top_ - y : top_ + y) + std::size_t{left_} * 4;
                for (unsigned x = 0; x < w; ++x, src += 4) {
                    *dst++ = src[2]; *dst++ = src[1]; *dst++ = src[0]; *dst++ = 255;
                }
            }
        }
        data->Unlock();
        if (!ok) error = "invalid video stride";
        return ok;
    }
};
}
std::unique_ptr<Decoder> platform_decoder() { return std::make_unique<Windows>(); }
}  // namespace jage::video
