#include "jage/audio/convolution.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>
#include <vector>

namespace jage::audio::dsp {
namespace {
constexpr std::uint32_t kHeadFft = 512, kHeadBins = 257;
constexpr std::uint32_t kTailFft = 8192, kTailBins = 4097, kRing = 16384;
constexpr std::uint32_t kBlocksPerTail = kTailBlock / kHeadBlock;

// The response channel that carries input channel `c` to output channel `o`, or -1.
int ir_channel(std::uint32_t channels, std::uint32_t c, std::uint32_t o) noexcept {
    if (channels == 1) return 0;
    if (channels == 2) return c == o ? static_cast<int>(o) : -1;
    return static_cast<int>(2 * c + o);
}

void multiply_add(float* acc_re, float* acc_im, const float* xr, const float* xi, const float* hr, const float* hi, std::uint32_t n) noexcept {
    for (std::uint32_t b = 0; b < n; ++b) {
        acc_re[b] += xr[b] * hr[b] - xi[b] * hi[b];
        acc_im[b] += xr[b] * hi[b] + xi[b] * hr[b];
    }
}
}  // namespace

std::size_t IrSpectra::bytes() const noexcept {
    return (head_re.size() + head_im.size() + tail_re.size() + tail_im.size()) * sizeof(float);
}

std::shared_ptr<const IrSpectra> make_ir_spectra(const float* samples, std::uint32_t frames, std::uint32_t channels,
                                                 std::uint32_t lead_frames, float rate) {
    if (samples == nullptr || frames == 0 || (channels != 1 && channels != 2 && channels != 4)) return nullptr;
    auto ir = std::make_shared<IrSpectra>();
    ir->channels = channels;
    ir->frames = frames;
    ir->lead_frames = lead_frames;
    ir->skip_frames = std::min({lead_frames, kHeadBlock, frames - 1});
    ir->rate = rate;
    const std::uint32_t used = frames - ir->skip_frames;
    const std::uint32_t head = std::min(used, kHeadFrames);
    ir->head_partitions = (head + kHeadBlock - 1) / kHeadBlock;
    ir->tail_partitions = used > kHeadFrames ? (used - kHeadFrames + kTailBlock - 1) / kTailBlock : 0;
    ir->head_re = fft::Buffer(static_cast<std::size_t>(channels) * ir->head_partitions * kHeadBins);
    ir->head_im = fft::Buffer(ir->head_re.size());
    ir->tail_re = fft::Buffer(static_cast<std::size_t>(channels) * ir->tail_partitions * kTailBins);
    ir->tail_im = fft::Buffer(ir->tail_re.size());
    fft::Real small(kHeadFft), large(kTailFft);
    std::vector<float> time(kTailFft);
    auto sample = [&](std::uint32_t c, std::uint32_t f) noexcept {
        const std::uint32_t at = ir->skip_frames + f;
        return at < frames ? samples[static_cast<std::size_t>(at) * channels + c] : 0.0f;
    };
    for (std::uint32_t c = 0; c < channels; ++c) {
        for (std::uint32_t k = 0; k < ir->head_partitions; ++k) {
            std::fill(time.begin(), time.end(), 0.0f);
            for (std::uint32_t f = 0; f < kHeadBlock; ++f) time[f] = sample(c, k * kHeadBlock + f);
            const std::size_t at = (static_cast<std::size_t>(c) * ir->head_partitions + k) * kHeadBins;
            small.forward(time.data(), ir->head_re.data() + at, ir->head_im.data() + at);
        }
        for (std::uint32_t k = 0; k < ir->tail_partitions; ++k) {
            std::fill(time.begin(), time.end(), 0.0f);
            for (std::uint32_t f = 0; f < kTailBlock; ++f) time[f] = sample(c, kHeadFrames + k * kTailBlock + f);
            const std::size_t at = (static_cast<std::size_t>(c) * ir->tail_partitions + k) * kTailBins;
            large.forward(time.data(), ir->tail_re.data() + at, ir->tail_im.data() + at);
        }
    }
    return ir;
}

Convolver::Convolver() { prepare(48000, 512); }

void Convolver::prepare(float rate, std::uint32_t max_block) {
    rate_ = rate;
    max_block_ = std::max<std::uint32_t>(1, max_block);
    queue_cap_ = kHeadBlock + max_block_;
    queue_ = fft::Buffer(static_cast<std::size_t>(queue_cap_) * 2);
    reset();
}

void Convolver::set(std::shared_ptr<const IrSpectra> spectra) {
    ir_ = std::move(spectra);
    in_ch_ = out_ch_ = 0;
    if (ir_ != nullptr) {
        in_ch_ = ir_->channels == 1 ? 1 : 2;
        out_ch_ = ir_->channels == 1 ? 1 : 2;
        const std::size_t head_slots = std::max<std::uint32_t>(1, ir_->head_partitions);
        const std::size_t tail_slots = ir_->tail_partitions;
        head_time_ = fft::Buffer(static_cast<std::size_t>(in_ch_) * kHeadFft);
        head_fdl_re_ = fft::Buffer(in_ch_ * head_slots * kHeadBins);
        head_fdl_im_ = fft::Buffer(head_fdl_re_.size());
        acc_re_ = fft::Buffer(static_cast<std::size_t>(out_ch_) * kHeadBins);
        acc_im_ = fft::Buffer(acc_re_.size());
        head_out_ = fft::Buffer(static_cast<std::size_t>(out_ch_) * kHeadFft);
        if (tail_slots > 0) {
            ring_ = fft::Buffer(static_cast<std::size_t>(in_ch_) * kRing);
            tail_fdl_re_ = fft::Buffer(in_ch_ * tail_slots * kTailBins);
            tail_fdl_im_ = fft::Buffer(tail_fdl_re_.size());
            tail_acc_re_ = fft::Buffer(static_cast<std::size_t>(out_ch_) * kTailBins);
            tail_acc_im_ = fft::Buffer(tail_acc_re_.size());
            tail_out_ = fft::Buffer(2 * static_cast<std::size_t>(out_ch_) * kTailBlock);
            tail_time_ = fft::Buffer(kTailFft);
            work_re_ = fft::Buffer(kTailFft / 2);
            work_im_ = fft::Buffer(kTailFft / 2);
        } else {
            for (fft::Buffer* b : {&ring_, &tail_fdl_re_, &tail_fdl_im_, &tail_acc_re_, &tail_acc_im_, &tail_out_, &tail_time_, &work_re_, &work_im_}) *b = fft::Buffer();
        }
    }
    reset();
}

void Convolver::reset() noexcept {
    for (fft::Buffer* b : {&head_time_, &head_fdl_re_, &head_fdl_im_, &acc_re_, &acc_im_, &head_out_, &ring_, &tail_fdl_re_, &tail_fdl_im_,
                           &tail_acc_re_, &tail_acc_im_, &tail_out_, &tail_time_, &work_re_, &work_im_, &queue_})
        b->zero();
    fill_ = head_pos_ = 0;
    blocks_ = frames_in_ = 0;
    // one head block of silence ahead: the latency that lets any callback length find its output ready
    queue_read_ = 0;
    queue_count_ = std::min(kHeadBlock, queue_cap_);
}

std::uint32_t Convolver::latency_frames() const noexcept { return kHeadBlock - (ir_ != nullptr ? ir_->skip_frames : 0); }

std::uint32_t Convolver::tail_units() const noexcept {
    if (ir_ == nullptr || ir_->tail_partitions == 0) return 0;
    return (in_ch_ + out_ch_) * tail_fft_.steps() + out_ch_ * ir_->tail_partitions;
}

std::size_t Convolver::bytes() const noexcept {
    std::size_t n = 0;
    for (const fft::Buffer* b : {&head_time_, &head_fdl_re_, &head_fdl_im_, &acc_re_, &acc_im_, &head_out_, &ring_, &tail_fdl_re_, &tail_fdl_im_,
                                 &tail_acc_re_, &tail_acc_im_, &tail_out_, &tail_time_, &work_re_, &work_im_, &queue_})
        n += b->size();
    return n * sizeof(float);
}

void Convolver::push_output(const float* left, const float* right) noexcept {
    std::uint32_t at = (queue_read_ + queue_count_) % queue_cap_;
    for (std::uint32_t f = 0; f < kHeadBlock; ++f) {
        queue_[2 * static_cast<std::size_t>(at)] = left[f];
        queue_[2 * static_cast<std::size_t>(at) + 1] = right[f];
        at = at + 1 == queue_cap_ ? 0 : at + 1;
    }
    queue_count_ = std::min(queue_cap_, queue_count_ + kHeadBlock);
}

void Convolver::process(const float* in_stereo, float* out_stereo, std::uint32_t frames) noexcept {
    if (ir_ == nullptr) {
        std::memset(out_stereo, 0, static_cast<std::size_t>(frames) * 2 * sizeof(float));
        return;
    }
    std::uint32_t done = 0;
    while (done < frames) {
        const std::uint32_t n = std::min(max_block_, frames - done);
        const float* in = in_stereo + static_cast<std::size_t>(done) * 2;
        for (std::uint32_t f = 0; f < n; ++f) {
            const float l = in[2 * f], r = in[2 * f + 1];
            if (in_ch_ == 1) {
                head_time_[kHeadBlock + fill_] = 0.5f * (l + r);
            } else {
                head_time_[kHeadBlock + fill_] = l;
                head_time_[kHeadFft + kHeadBlock + fill_] = r;
            }
            if (++fill_ == kHeadBlock) {
                run_block();
                fill_ = 0;
            }
        }
        float* out = out_stereo + static_cast<std::size_t>(done) * 2;
        for (std::uint32_t f = 0; f < n; ++f) {
            const bool have = queue_count_ > 0;
            out[2 * f] = have ? queue_[2 * static_cast<std::size_t>(queue_read_)] : 0.0f;
            out[2 * f + 1] = have ? queue_[2 * static_cast<std::size_t>(queue_read_) + 1] : 0.0f;
            if (have) {
                queue_read_ = queue_read_ + 1 == queue_cap_ ? 0 : queue_read_ + 1;
                --queue_count_;
            }
        }
        done += n;
    }
}

void Convolver::run_block() noexcept {
    const auto start = std::chrono::steady_clock::now();
    const IrSpectra& ir = *ir_;
    const std::uint32_t slots = std::max<std::uint32_t>(1, ir.head_partitions);
    const bool tail = ir.tail_partitions > 0;
    // the block's input enters the tail's ring
    if (tail) {
        for (std::uint32_t c = 0; c < in_ch_; ++c) {
            float* ring = ring_.data() + static_cast<std::size_t>(c) * kRing;
            const float* src = head_time_.data() + static_cast<std::size_t>(c) * kHeadFft + kHeadBlock;
            const std::uint32_t at = static_cast<std::uint32_t>(frames_in_ % kRing);
            std::memcpy(ring + at, src, kHeadBlock * sizeof(float));
        }
    }
    frames_in_ += kHeadBlock;
    for (std::uint32_t c = 0; c < in_ch_; ++c) {
        const std::size_t slot = (static_cast<std::size_t>(c) * slots + head_pos_) * kHeadBins;
        head_fft_.forward(head_time_.data() + static_cast<std::size_t>(c) * kHeadFft, head_fdl_re_.data() + slot, head_fdl_im_.data() + slot);
    }
    for (std::uint32_t o = 0; o < out_ch_; ++o) {
        float* ar = acc_re_.data() + static_cast<std::size_t>(o) * kHeadBins;
        float* ai = acc_im_.data() + static_cast<std::size_t>(o) * kHeadBins;
        std::memset(ar, 0, kHeadBins * sizeof(float));
        std::memset(ai, 0, kHeadBins * sizeof(float));
        for (std::uint32_t c = 0; c < in_ch_; ++c) {
            const int h = ir_channel(ir.channels, c, o);
            if (h < 0) continue;
            for (std::uint32_t k = 0; k < ir.head_partitions; ++k) {
                const std::uint32_t s = (head_pos_ + slots - k) % slots;
                const std::size_t x = (static_cast<std::size_t>(c) * slots + s) * kHeadBins;
                const std::size_t hp = (static_cast<std::size_t>(h) * ir.head_partitions + k) * kHeadBins;
                multiply_add(ar, ai, head_fdl_re_.data() + x, head_fdl_im_.data() + x, ir.head_re.data() + hp, ir.head_im.data() + hp, kHeadBins);
            }
        }
        float* out = head_out_.data() + static_cast<std::size_t>(o) * kHeadFft;
        head_fft_.inverse(ar, ai, out);
    }
    head_pos_ = (head_pos_ + 1) % slots;
    std::uint32_t units_run = 0;
    if (tail) {
        if (blocks_ >= 2 * kBlocksPerTail) {
            const std::uint64_t j = (blocks_ - 2 * kBlocksPerTail) / kBlocksPerTail;
            const std::uint32_t off = static_cast<std::uint32_t>((blocks_ - 2 * kBlocksPerTail) % kBlocksPerTail) * kHeadBlock;
            for (std::uint32_t o = 0; o < out_ch_; ++o) {
                const float* t = tail_out_.data() + ((j & 1) * out_ch_ + o) * static_cast<std::size_t>(kTailBlock) + off;
                float* out = head_out_.data() + static_cast<std::size_t>(o) * kHeadFft + kHeadBlock;
                for (std::uint32_t f = 0; f < kHeadBlock; ++f) out[f] += t[f];
            }
        }
        if (blocks_ >= kBlocksPerTail) {
            const std::uint64_t j = (blocks_ - kBlocksPerTail) / kBlocksPerTail;
            const std::uint32_t b = static_cast<std::uint32_t>((blocks_ - kBlocksPerTail) % kBlocksPerTail);
            const std::uint32_t total = tail_units();
            const std::uint32_t first = b * total / kBlocksPerTail, last = (b + 1) * total / kBlocksPerTail;
            for (std::uint32_t u = first; u < last; ++u) run_tail_unit(j, u);
            units_run = last - first;
        }
    }
    const float* l = head_out_.data() + kHeadBlock;
    const float* r = out_ch_ == 2 ? head_out_.data() + kHeadFft + kHeadBlock : l;
    push_output(l, r);
    for (std::uint32_t c = 0; c < in_ch_; ++c) {
        float* t = head_time_.data() + static_cast<std::size_t>(c) * kHeadFft;
        std::memcpy(t, t + kHeadBlock, kHeadBlock * sizeof(float));
    }
    ++blocks_;
    const auto ns = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
    ++times_.blocks;
    times_.total_ns += ns;
    times_.slowest_ns = std::max(times_.slowest_ns, ns);
    times_.most_tail_units = std::max(times_.most_tail_units, units_run);
}

// One step of tail block `block` (input frames 4096 (block - 1) to 4096 (block + 1)): forward steps per input channel, then the
// spectrum products per output channel and partition, then the inverse steps per output channel.
void Convolver::run_tail_unit(std::uint64_t block, std::uint32_t unit) noexcept {
    const IrSpectra& ir = *ir_;
    const std::uint32_t steps = tail_fft_.steps(), parts = ir.tail_partitions;
    const std::uint32_t slot = static_cast<std::uint32_t>(block % parts);
    if (unit < in_ch_ * steps) {
        const std::uint32_t c = unit / steps, step = unit % steps;
        if (step == 0) {
            const float* ring = ring_.data() + static_cast<std::size_t>(c) * kRing;
            const std::uint64_t from = block * kTailBlock + kRing - kTailBlock;
            for (std::uint32_t f = 0; f < kTailFft; ++f) tail_time_[f] = ring[(from + f) % kRing];
        }
        const std::size_t x = (static_cast<std::size_t>(c) * parts + slot) * kTailBins;
        tail_fft_.forward_step(step, tail_time_.data(), tail_fdl_re_.data() + x, tail_fdl_im_.data() + x, work_re_.data(), work_im_.data());
        return;
    }
    unit -= in_ch_ * steps;
    if (unit < out_ch_ * parts) {
        const std::uint32_t o = unit / parts, k = unit % parts;
        float* ar = tail_acc_re_.data() + static_cast<std::size_t>(o) * kTailBins;
        float* ai = tail_acc_im_.data() + static_cast<std::size_t>(o) * kTailBins;
        if (k == 0) {
            std::memset(ar, 0, kTailBins * sizeof(float));
            std::memset(ai, 0, kTailBins * sizeof(float));
        }
        const std::uint32_t s = (slot + parts - k) % parts;
        for (std::uint32_t c = 0; c < in_ch_; ++c) {
            const int h = ir_channel(ir.channels, c, o);
            if (h < 0) continue;
            const std::size_t x = (static_cast<std::size_t>(c) * parts + s) * kTailBins;
            const std::size_t hp = (static_cast<std::size_t>(h) * parts + k) * kTailBins;
            multiply_add(ar, ai, tail_fdl_re_.data() + x, tail_fdl_im_.data() + x, ir.tail_re.data() + hp, ir.tail_im.data() + hp, kTailBins);
        }
        return;
    }
    unit -= out_ch_ * parts;
    const std::uint32_t o = unit / steps, step = unit % steps;
    const float* ar = tail_acc_re_.data() + static_cast<std::size_t>(o) * kTailBins;
    const float* ai = tail_acc_im_.data() + static_cast<std::size_t>(o) * kTailBins;
    tail_fft_.inverse_step(step, ar, ai, tail_time_.data(), work_re_.data(), work_im_.data());
    if (step + 1 == steps) {
        float* dst = tail_out_.data() + ((block & 1) * out_ch_ + o) * static_cast<std::size_t>(kTailBlock);
        std::memcpy(dst, tail_time_.data() + kTailBlock, kTailBlock * sizeof(float));
    }
}

}  // namespace jage::audio::dsp
