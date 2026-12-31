#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>

#include "jage/audio/fft.hpp"

// Partitioned convolution in the frequency domain (manual 30, "Convolution"): a head of 256-frame partitions, a tail of 4096-frame
// partitions whose transforms are spread over the head blocks that follow, all on the calling thread, allocation-free in process.
namespace jage::audio::dsp {

inline constexpr std::uint32_t kHeadBlock = 256;
inline constexpr std::uint32_t kHeadFrames = 8192;
inline constexpr std::uint32_t kTailBlock = 4096;

// A response's partition spectra, immutable once made and shared by every instance that plays it.
struct IrSpectra {
    std::uint32_t channels = 0, frames = 0, lead_frames = 0, skip_frames = 0;
    std::uint32_t head_partitions = 0, tail_partitions = 0;
    float rate = 48000;
    fft::Buffer head_re, head_im;  // [channel][partition][257]
    fft::Buffer tail_re, tail_im;  // [channel][partition][4097]
    [[nodiscard]] std::size_t bytes() const noexcept;
};

// `samples` interleaved with 1, 2 or 4 channels (4: LL, LR, RL, RR); null for another count or no frames.
[[nodiscard]] std::shared_ptr<const IrSpectra> make_ir_spectra(const float* samples, std::uint32_t frames, std::uint32_t channels,
                                                              std::uint32_t lead_frames, float rate);

// Head block times of a running convolver, measured on the calling thread.
struct ConvolverTimes {
    std::uint64_t blocks = 0, total_ns = 0, slowest_ns = 0;
    std::uint32_t most_tail_units = 0;  // the most tail steps one head block ran
};

class Convolver {
public:
    Convolver();
    void prepare(float rate, std::uint32_t max_block);
    // Only while not running: takes the response and clears the state.
    void set(std::shared_ptr<const IrSpectra> spectra);
    void reset() noexcept;
    // Interleaved stereo in, the wet interleaved stereo written to `out_stereo`; any frame count.
    void process(const float* in_stereo, float* out_stereo, std::uint32_t frames) noexcept;
    [[nodiscard]] std::uint32_t latency_frames() const noexcept;
    // How long an input is heard after it: the response's length and the latency, to a whole head block.
    [[nodiscard]] std::uint32_t hold_frames() const noexcept { return ir_ != nullptr ? ir_->frames + 2 * kHeadBlock : 0; }
    [[nodiscard]] std::size_t bytes() const noexcept;
    [[nodiscard]] const ConvolverTimes& times() const noexcept { return times_; }
    void clear_times() noexcept { times_ = {}; }
    // Tail steps per 4096-frame block, spread over 16 head blocks.
    [[nodiscard]] std::uint32_t tail_units() const noexcept;

private:
    void run_block() noexcept;
    void run_tail_unit(std::uint64_t block, std::uint32_t unit) noexcept;
    void push_output(const float* left, const float* right) noexcept;

    fft::Real head_fft_{512}, tail_fft_{8192};
    std::shared_ptr<const IrSpectra> ir_;
    float rate_ = 48000;
    std::uint32_t max_block_ = 512, in_ch_ = 0, out_ch_ = 0, fill_ = 0, head_pos_ = 0;
    std::uint64_t blocks_ = 0, frames_in_ = 0;
    fft::Buffer head_time_;           // [in channel][512]: the block before and the block filling
    fft::Buffer head_fdl_re_, head_fdl_im_;
    fft::Buffer acc_re_, acc_im_;     // [out channel][257]
    fft::Buffer head_out_;            // [out channel][512]
    fft::Buffer ring_;                // [in channel][16384] of input frames
    fft::Buffer tail_fdl_re_, tail_fdl_im_;
    fft::Buffer tail_acc_re_, tail_acc_im_;  // [out channel][4097]
    fft::Buffer tail_out_;            // [2][out channel][4096]
    fft::Buffer tail_time_, work_re_, work_im_;
    fft::Buffer queue_;               // interleaved stereo ring
    std::uint32_t queue_cap_ = 0, queue_read_ = 0, queue_count_ = 0;
    ConvolverTimes times_{};
};

}  // namespace jage::audio::dsp
