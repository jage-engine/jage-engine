#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "jage/assets/audio.hpp"
#include "jage/audio/audio.hpp"
#include "jage/core/timing.hpp"
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN


namespace jage::video {
struct Info {
    std::uint32_t width = 0, height = 0;
    double fps = 0, duration = 0;
    bool sound = false;
    [[nodiscard]] bool valid() const noexcept {
        return width && height && width <= 4096 && height <= 4096 && fps >= 1 && fps <= 240 && duration > 0 && duration <= 600;
    }
};
struct Frame {
    double pts = 0;
    bool wrap = false;
    std::vector<std::uint8_t> rgba;
};
class Decoder {
public:
    virtual ~Decoder() = default;
    // Named before open. Every call below ends early with false once the flag is true.
    void watch(const std::atomic<bool>& stop) noexcept { stop_ = &stop; }
    virtual bool open(const std::string& path, Info& info, jage::assets::AudioClip& sound, std::string& error) = 0;
    virtual bool seek(double seconds, std::string& error) = 0;
    // End of track returns false with an empty error.
    virtual bool read(Frame& frame, std::string& error) = 0;
protected:
    // Asked per packet or buffer by a loop or a wait inside open, seek and read.
    [[nodiscard]] bool stopped() const noexcept { return stop_ != nullptr && stop_->load(std::memory_order_relaxed); }
private:
    const std::atomic<bool>* stop_ = nullptr;
};
using Factory = std::unique_ptr<Decoder> (*)();
std::unique_ptr<Decoder> platform_decoder();
// Device: the native output, the whole minute, the seek by the wall clock. Host: the same on the null output.
// Suite: the last quarter on the null output, the seek by the worker's own work, which the machine's load leaves alone.
enum class Verify : std::uint8_t { Device, Host, Suite };
[[nodiscard]] jage::core::TimingMeasure verify(const std::string& path, Verify how);
#if defined(JAGE_VIDEO_EXTERNAL)
void register_decoder(Factory decoder);
#endif
struct Options {
    bool loop = false;
    float volume = 1;
    std::string bus;
};
struct Stats {
    std::uint64_t displayed = 0, dropped = 0, loops = 0;
    double clock = 0, offset_ms = 0;
    std::uint32_t seek_pictures = 0;  // decoded for the last seek until its first picture
    double seek_cpu_ms = 0;           // the worker's CPU time for them
    bool finished = false;
};
class Player {
public:
    explicit Player(jage::audio::Engine& mixer, Factory create = platform_decoder);
    ~Player();
    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;
    bool play(std::string path, Options options = {});
    void stop();
    // Clamped to the track. Its end finishes the movie, and starts a looping one over. False without a track or for a value that is not finite.
    bool seek(double seconds);
    void volume(float gain);
    // Moves the newest due picture to the caller. A false result leaves its last picture in place.
    bool update(double dt, Frame& frame);
    [[nodiscard]] const Info& info() const noexcept { return info_; }
    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
private:
    struct Worker;
    std::unique_ptr<Worker> worker_;
    jage::audio::Engine& mixer_;
    Factory create_;
    jage::audio::VoiceHandle voice_;
    Info info_;
    Options options_;
    Stats stats_;
    std::string error_;
    double start_ = 0, period_ = 0;
    bool started_ = false;
};
}  // namespace jage::video

JAGE_FP_STRICT_END
