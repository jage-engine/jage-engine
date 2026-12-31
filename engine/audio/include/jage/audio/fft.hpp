#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

// The real transform of the convolution reverb (manual 30, "Convolution"): split real and imaginary arrays, no std::complex.
namespace jage::audio::fft {

// Floats aligned to 64 bytes, zeroed at construction; moves, never copies.
class Buffer {
public:
    Buffer() noexcept = default;
    explicit Buffer(std::size_t count);
    Buffer(Buffer&& other) noexcept;
    Buffer& operator=(Buffer&& other) noexcept;
    Buffer(const Buffer&) = delete;
    Buffer& operator=(const Buffer&) = delete;
    ~Buffer();
    [[nodiscard]] float* data() noexcept { return data_; }
    [[nodiscard]] const float* data() const noexcept { return data_; }
    [[nodiscard]] std::size_t size() const noexcept { return size_; }
    [[nodiscard]] float& operator[](std::size_t i) noexcept { return data_[i]; }
    [[nodiscard]] float operator[](std::size_t i) const noexcept { return data_[i]; }
    void zero() noexcept;

private:
    float* data_ = nullptr;
    std::size_t size_ = 0;
};

// A real transform of 512 or 8192 points: size/2 + 1 bins, inverse(forward(x)) == x.
class Real {
public:
    explicit Real(std::uint32_t size);
    [[nodiscard]] std::uint32_t size() const noexcept { return n_; }
    [[nodiscard]] std::uint32_t bins() const noexcept { return n_ / 2 + 1; }
    void forward(const float* in, float* re, float* im) noexcept;
    void inverse(const float* re, const float* im, float* out) noexcept;

    // The same transforms in steps of like cost (pack, one butterfly stage each, split): steps() calls, step 0 first.
    [[nodiscard]] std::uint32_t steps() const noexcept { return stages_ + 2; }
    // `work_re` and `work_im` hold size/2 floats each and carry the state between the steps of one transform.
    void forward_step(std::uint32_t step, const float* in, float* re, float* im, float* work_re, float* work_im) const noexcept;
    void inverse_step(std::uint32_t step, const float* re, const float* im, float* out, float* work_re, float* work_im) const noexcept;

private:
    void stage(std::uint32_t s, float* ar, float* ai) const noexcept;
    std::uint32_t n_ = 0, m_ = 0, stages_ = 0;
    Buffer tw_re_, tw_im_;      // per butterfly stage, contiguous: stage s holds 2^(s-1) twiddles
    Buffer split_re_, split_im_; // e^(-2 pi i k / n), k = 0..n/2
    Buffer work_re_, work_im_;
    std::vector<std::uint32_t> rev_;  // bit reversal of n/2 indices
};

}  // namespace jage::audio::fft
