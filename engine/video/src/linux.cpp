#include "mp4.hpp"
#include "track.hpp"
#include "jage/platform/file.hpp"
#include <dav1d/dav1d.h>
#include <opus.h>
#include <algorithm>
#include <array>
#include <cstring>

namespace jage::video {
namespace {
template <class Stopped>
bool audio(const Tracks& tracks, jage::assets::AudioClip& pcm, const Stopped& stopped) {
    pcm.channels = 2;
    pcm.sample_rate = 48000;
    int result = 0;
    std::unique_ptr<OpusDecoder, decltype(&opus_decoder_destroy)> decoder(opus_decoder_create(48000, 2, &result), opus_decoder_destroy);
    if (!decoder || result != OPUS_OK) return false;
    std::array<opus_int16, 5760 * 2> buffer{};
    std::size_t skip = tracks.skip * 2u;
    for (const Sample& s : tracks.audio) {
        if (stopped()) return false;
        const int n = opus_decode(decoder.get(), s.bytes.data(), static_cast<int>(s.bytes.size()), buffer.data(), 5760, 0);
        if (n <= 0) return false;
        const std::size_t count = static_cast<std::size_t>(n) * 2, first = std::min(skip, count);
        skip -= first;
        if (first == count) continue;
        float* out = place_sound(pcm, tracks.delay, count - first);
        if (out == nullptr) return false;
        for (std::size_t i = first; i < count; ++i) *out++ = static_cast<float>(buffer[i]) / 32768.0f;
    }
    return !pcm.samples.empty();
}
bool convert(const Dav1dPicture& p, const Info& info, Frame& out) {
    if (p.p.bpc != 8 || p.p.layout != DAV1D_PIXEL_LAYOUT_I420 ||
        p.p.w != static_cast<int>(info.width) || p.p.h != static_cast<int>(info.height)) return false;
    const auto named = p.seq_hdr ? p.seq_hdr->mtrx : DAV1D_MC_UNKNOWN;
    const Matrix matrix = named == DAV1D_MC_BT709 ? Matrix::Bt709 : named == DAV1D_MC_UNKNOWN ? Matrix::Unnamed : Matrix::Other;
    Planes planes;
    planes.y = static_cast<const std::uint8_t*>(p.data[0]);
    planes.u = static_cast<const std::uint8_t*>(p.data[1]);
    planes.v = static_cast<const std::uint8_t*>(p.data[2]);
    planes.y_row = p.stride[0];
    planes.u_row = planes.v_row = p.stride[1];
    to_rgba(planes, info.width, info.height, bt709(matrix, info.height), out.rgba);
    return true;
}
class Linux final : public Decoder {
    jage::platform::MappedFile file_;
    Tracks tracks_;
    Info info_;
    Dav1dContext* ctx_ = nullptr;
    Dav1dData input_{};
    std::size_t cursor_ = 0;
public:
    ~Linux() override { dav1d_data_unref(&input_); if (ctx_) dav1d_close(&ctx_); }
    bool open(const std::string& path, Info& info, jage::assets::AudioClip& pcm, std::string& error) override {
        if (!file_.open(path) || !demux(file_.bytes(), tracks_, info_)) { error = "expected a Linux AV1 and Opus MP4 rendition"; return false; }
        if (info_.sound && !audio(tracks_, pcm, [this] { return stopped(); })) { error = "invalid Opus soundtrack"; return false; }
        Dav1dSettings settings;
        dav1d_default_settings(&settings);
        settings.n_threads = 3;
        settings.max_frame_delay = 1;
        settings.frame_size_limit = 4096 * 4096;
        settings.logger.callback = nullptr;
        if (dav1d_open(&ctx_, &settings) < 0) { error = "could not start dav1d"; return false; }
        info = info_;
        return true;
    }
    bool seek(double seconds, std::string&) override {
        dav1d_data_unref(&input_);
        dav1d_flush(ctx_);
        cursor_ = 0;
        for (std::size_t i = 0; i < tracks_.pictures.size() && tracks_.pictures[i].pts <= seconds; ++i)
            if (tracks_.pictures[i].sync) cursor_ = i;
        return true;
    }
    bool read(Frame& out, std::string& error) override {
        while (!stopped()) {
            if (!input_.sz && cursor_ < tracks_.pictures.size()) {
                const Sample& s = tracks_.pictures[cursor_];
                auto* data = dav1d_data_create(&input_, s.bytes.size());
                if (!data) { error = "AV1 packet allocation failed"; return false; }
                std::memcpy(data, s.bytes.data(), s.bytes.size());
                input_.m.timestamp = static_cast<std::int64_t>(cursor_++);
            }
            if (input_.sz) {
                const int sent = dav1d_send_data(ctx_, &input_);
                if (sent < 0 && sent != DAV1D_ERR(EAGAIN)) { error = "invalid AV1 packet"; return false; }
            }
            Dav1dPicture picture{};
            const int got = dav1d_get_picture(ctx_, &picture);
            if (got == DAV1D_ERR(EAGAIN)) {
                if (input_.sz) { error = "AV1 decoder stalled"; return false; }
                if (cursor_ == tracks_.pictures.size()) return false;
                continue;
            }
            if (got < 0) { error = "invalid AV1 picture"; return false; }
            const auto i = static_cast<std::size_t>(picture.m.timestamp);
            const bool ok = i < tracks_.pictures.size() && convert(picture, info_, out);
            dav1d_picture_unref(&picture);
            if (!ok) { error = "unsupported AV1 picture"; return false; }
            out.pts = tracks_.pictures[i].pts;
            return true;
        }
        return false;
    }
};
}
std::unique_ptr<Decoder> platform_decoder() { return std::make_unique<Linux>(); }
}  // namespace jage::video
