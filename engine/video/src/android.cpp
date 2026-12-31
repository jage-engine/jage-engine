#include "track.hpp"
#include "jage/platform/file.hpp"
#include "jage/platform/time.hpp"
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkImageReader.h>
#include <fcntl.h>
#include <unistd.h>
#include <algorithm>
#include <cstring>

namespace jage::video {
namespace {
using namespace jage;
using Format = std::unique_ptr<AMediaFormat, decltype(&AMediaFormat_delete)>;
int integer(AMediaFormat* format, const char* key) {
    std::int32_t value = 0;
    AMediaFormat_getInt32(format, key, &value);
    return value;
}
struct Plane {
    std::uint8_t* data = nullptr;
    int row = 0, pixel = 0, size = 0;
    bool open(AImage* image, int i, int width, int height) {
        return AImage_getPlaneData(image, i, &data, &size) == AMEDIA_OK && data &&
               AImage_getPlanePixelStride(image, i, &pixel) == AMEDIA_OK && pixel > 0 &&
               AImage_getPlaneRowStride(image, i, &row) == AMEDIA_OK && row > 0 &&
               std::int64_t{row} * (height-1) + std::int64_t{pixel} * (width-1) < size;
    }
};
template <class Stopped>
bool copy_image(AImageReader* images, const Info& info, bool hd, Frame& frame, const Stopped& stopped) {
    AImage* raw = nullptr;
    const auto until = platform::monotonic_ns() + 2000000000;
    while (AImageReader_acquireNextImage(images, &raw) == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE && platform::monotonic_ns() < until && !stopped())
        platform::sleep_ns(200000);
    if (!raw) return false;
    std::unique_ptr<AImage, decltype(&AImage_delete)> image(raw, AImage_delete);
    const int w = static_cast<int>(info.width), h = static_cast<int>(info.height);
    Plane y, u, v;
    if (!y.open(raw, 0, w, h) || !u.open(raw, 1, (w+1)/2, (h+1)/2) || !v.open(raw, 2, (w+1)/2, (h+1)/2)) return false;
    to_rgba({y.data, u.data, v.data, y.row, u.row, v.row, y.pixel, u.pixel, v.pixel}, info.width, info.height, hd, frame.rgba);
    return true;
}
class Android final : public Decoder {
    AMediaExtractor* input_ = nullptr;
    AMediaCodec* codec_ = nullptr;
    AImageReader* images_ = nullptr;
    Info info_;
    bool drained_ = false, end_ = false, hd_ = false;
    double sound_start_ = 0;  // the first sound packet's time; a codec that trims its priming stamps its first samples later
    void close() {
        if (codec_) { AMediaCodec_stop(codec_); AMediaCodec_delete(codec_); codec_ = nullptr; }
        if (input_) { AMediaExtractor_delete(input_); input_ = nullptr; }
        if (images_) { AImageReader_delete(images_); images_ = nullptr; }
        drained_ = end_ = false;
    }
    bool select(int fd, off64_t length, bool video, bool& found) {
        input_ = AMediaExtractor_new();
        if (!input_ || AMediaExtractor_setDataSourceFd(input_, fd, 0, length) != AMEDIA_OK) return false;
        const auto count = AMediaExtractor_getTrackCount(input_);
        for (std::size_t i = 0; i < count; ++i) {
            Format f(AMediaExtractor_getTrackFormat(input_, i), AMediaFormat_delete);
            const char* mime = nullptr;
            if (!f || !AMediaFormat_getString(f.get(), "mime", &mime) || std::strncmp(mime, video ? "video/" : "audio/", 6)) continue;
            if (AMediaExtractor_selectTrack(input_, i) != AMEDIA_OK) return false;
            ANativeWindow* surface = nullptr;
            if (video) {
                const int width = integer(f.get(), "width"), height = integer(f.get(), "height");
                std::int64_t duration = 0;
                if (!AMediaFormat_getInt64(f.get(), "durationUs", &duration)) return false;
                info_.duration = static_cast<double>(duration) / 1e6;
                info_.width = static_cast<unsigned>(width);
                info_.height = static_cast<unsigned>(height);
                info_.fps = integer(f.get(), "frame-rate");
                // MediaFormat's COLOR_STANDARD_BT709 is 1; a track without the key follows its size
                const int standard = integer(f.get(), "color-standard");
                hd_ = bt709(standard == 1 ? Matrix::Bt709 : standard == 0 ? Matrix::Unnamed : Matrix::Other, info_.height);
                if (!info_.valid() || AImageReader_new(width, height, AIMAGE_FORMAT_YUV_420_888, 3, &images_) != AMEDIA_OK ||
                    AImageReader_getWindow(images_, &surface) != AMEDIA_OK) return false;
            } else sound_start_ = static_cast<double>(std::max<std::int64_t>(0, AMediaExtractor_getSampleTime(input_))) / 1e6;
            codec_ = AMediaCodec_createDecoderByType(mime);
            found = true;
            return codec_ && AMediaCodec_configure(codec_, f.get(), surface, nullptr, 0) == AMEDIA_OK && AMediaCodec_start(codec_) == AMEDIA_OK;
        }
        return !video;
    }
    bool feed() {
        if (drained_) return true;
        const auto slot = AMediaCodec_dequeueInputBuffer(codec_, 0);
        if (slot < 0) return slot == AMEDIACODEC_INFO_TRY_AGAIN_LATER;
        const auto index = static_cast<std::size_t>(slot);
        std::size_t capacity = 0;
        auto* data = AMediaCodec_getInputBuffer(codec_, index, &capacity);
        if (!data) return false;
        const auto n = AMediaExtractor_readSampleData(input_, data, capacity);
        if (n < 0) {
            drained_ = true;
            return AMediaCodec_queueInputBuffer(codec_, index, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) == AMEDIA_OK;
        }
        const auto pts = std::max<std::int64_t>(0, AMediaExtractor_getSampleTime(input_));
        if (static_cast<std::size_t>(n) > capacity || AMediaCodec_queueInputBuffer(codec_, index, 0, static_cast<std::size_t>(n),
            static_cast<std::uint64_t>(pts), 0) != AMEDIA_OK) return false;
        AMediaExtractor_advance(input_);
        return true;
    }
    bool next(Frame* frame, assets::AudioClip* pcm) {
        const auto until = platform::monotonic_ns() + 5000000000LL;
        while (!end_ && !stopped() && platform::monotonic_ns() < until) {
            if (!feed()) return false;
            AMediaCodecBufferInfo out{};
            const auto slot = AMediaCodec_dequeueOutputBuffer(codec_, &out, 1000);
            if (slot == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED && pcm) {
                Format f(AMediaCodec_getOutputFormat(codec_), AMediaFormat_delete);
                if (!f) return false;
                const int ch = integer(f.get(), "channel-count"), rate = integer(f.get(), "sample-rate");
                if (ch < 1 || ch > 2 || rate < 8000 || rate > 96000 || integer(f.get(), "pcm-encoding") > 2) return false;
                pcm->channels = static_cast<std::uint16_t>(ch);
                pcm->sample_rate = static_cast<unsigned>(rate);
            }
            if (slot < 0) continue;
            const auto index = static_cast<std::size_t>(slot);
            end_ = (out.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) != 0;
            const bool picture = frame && out.size > 0;
            if (pcm && out.size > 0) {
                std::size_t size = 0;
                const auto* data = AMediaCodec_getOutputBuffer(codec_, index, &size);
                if (!data || out.offset < 0 || static_cast<unsigned>(out.offset) > size ||
                    static_cast<unsigned>(out.size) > size - static_cast<unsigned>(out.offset) || out.size % 2) return false;
                const double at = pcm->samples.empty() ? sound_start_ : static_cast<double>(out.presentationTimeUs) / 1e6;
                float* to = place_sound(*pcm, at, static_cast<unsigned>(out.size) / 2);
                if (!to) return false;
                data += out.offset;
                for (int i = 0; i < out.size; i += 2) {
                    std::int16_t sample;
                    std::memcpy(&sample, data+i, 2);
                    *to++ = static_cast<float>(sample) / 32768.0f;
                }
            }
            if (AMediaCodec_releaseOutputBuffer(codec_, index, picture) != AMEDIA_OK) return false;
            if (picture) {
                frame->pts = static_cast<double>(out.presentationTimeUs) / 1e6;
                return copy_image(images_, info_, hd_, *frame, [this] { return stopped(); });
            }
            if (pcm && out.size > 0) return true;
        }
        return false;
    }
public:
    ~Android() override { close(); }
    bool open(const std::string& path, Info& info, assets::AudioClip& pcm, std::string& error) override {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) { error = "cannot open movie"; return false; }
        const auto length = lseek64(fd, 0, SEEK_END);
        bool hasAudio = false, hasVideo = false;
        bool ok = length > 0 && select(fd, length, false, hasAudio);
        if (ok && hasAudio) {
            while (!end_ && !stopped() && next(nullptr, &pcm)) {}
            ok = end_ && !pcm.samples.empty();
        }
        close();
        ok = ok && select(fd, length, true, hasVideo);
        ::close(fd);
        info_.sound = hasAudio;
        info = info_;
        if (!ok) error = "MediaCodec track setup failed";
        return ok;
    }
    bool seek(double seconds, std::string& error) override {
        drained_ = end_ = false;
        if (AMediaCodec_flush(codec_) == AMEDIA_OK && AMediaExtractor_seekTo(input_, static_cast<std::int64_t>(seconds * 1e6), AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC) == AMEDIA_OK) return true;
        error = "MediaCodec seek failed";
        return false;
    }
    bool read(Frame& frame, std::string& error) override {
        if (next(&frame, nullptr)) return true;
        if (!end_) error = "MediaCodec frame decode failed";
        return false;
    }
};
}
std::unique_ptr<Decoder> platform_decoder() { return std::make_unique<Android>(); }
}  // namespace jage::video
