#include "jage/audio/fft.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <new>

namespace jage::audio::fft {
namespace {
constexpr std::align_val_t kAlign{64};
constexpr double kTwoPi = 6.283185307179586476925;
}  // namespace

Buffer::Buffer(std::size_t count) : size_(count) {
    if (count == 0) return;
    data_ = static_cast<float*>(::operator new(count * sizeof(float), kAlign));
    zero();
}

Buffer::Buffer(Buffer&& other) noexcept : data_(other.data_), size_(other.size_) {
    other.data_ = nullptr;
    other.size_ = 0;
}

Buffer& Buffer::operator=(Buffer&& other) noexcept {
    if (this != &other) {
        if (data_ != nullptr) ::operator delete(data_, kAlign);
        data_ = other.data_;
        size_ = other.size_;
        other.data_ = nullptr;
        other.size_ = 0;
    }
    return *this;
}

Buffer::~Buffer() {
    if (data_ != nullptr) ::operator delete(data_, kAlign);
}

void Buffer::zero() noexcept {
    if (size_ != 0) std::memset(data_, 0, size_ * sizeof(float));
}

Real::Real(std::uint32_t size) : n_(size), m_(size / 2) {
    while ((1u << stages_) < m_) ++stages_;
    tw_re_ = Buffer(m_);
    tw_im_ = Buffer(m_);
    for (std::uint32_t s = 1; s <= stages_; ++s) {
        const std::uint32_t half = 1u << (s - 1);
        for (std::uint32_t k = 0; k < half; ++k) {
            const double a = -kTwoPi * static_cast<double>(k) / static_cast<double>(2 * half);
            tw_re_[half - 1 + k] = static_cast<float>(std::cos(a));
            tw_im_[half - 1 + k] = static_cast<float>(std::sin(a));
        }
    }
    split_re_ = Buffer(m_ + 1);
    split_im_ = Buffer(m_ + 1);
    for (std::uint32_t k = 0; k <= m_; ++k) {
        const double a = -kTwoPi * static_cast<double>(k) / static_cast<double>(n_);
        split_re_[k] = static_cast<float>(std::cos(a));
        split_im_[k] = static_cast<float>(std::sin(a));
    }
    work_re_ = Buffer(m_);
    work_im_ = Buffer(m_);
    rev_.assign(m_, 0);
    for (std::uint32_t i = 0; i < m_; ++i) {
        std::uint32_t r = 0;
        for (std::uint32_t b = 0; b < stages_; ++b) r |= ((i >> b) & 1u) << (stages_ - 1 - b);
        rev_[i] = r;
    }
}

void Real::stage(std::uint32_t s, float* ar, float* ai) const noexcept {
    const std::uint32_t half = 1u << (s - 1);
    const float* wr = tw_re_.data() + (half - 1);
    const float* wi = tw_im_.data() + (half - 1);
    for (std::uint32_t j = 0; j < m_; j += 2 * half) {
        float* xr = ar + j;
        float* xi = ai + j;
        float* yr = ar + j + half;
        float* yi = ai + j + half;
        for (std::uint32_t k = 0; k < half; ++k) {
            const float tr = wr[k] * yr[k] - wi[k] * yi[k];
            const float ti = wr[k] * yi[k] + wi[k] * yr[k];
            yr[k] = xr[k] - tr;
            yi[k] = xi[k] - ti;
            xr[k] += tr;
            xi[k] += ti;
        }
    }
}

void Real::forward_step(std::uint32_t step, const float* in, float* re, float* im, float* work_re, float* work_im) const noexcept {
    if (step == 0) {
        for (std::uint32_t i = 0; i < m_; ++i) {
            work_re[rev_[i]] = in[2 * i];
            work_im[rev_[i]] = in[2 * i + 1];
        }
    } else if (step <= stages_) {
        stage(step, work_re, work_im);
    } else {
        const std::uint32_t mask = m_ - 1;
        for (std::uint32_t k = 0; k <= m_; ++k) {
            const std::uint32_t a = k & mask, b = (m_ - k) & mask;
            const float er = 0.5f * (work_re[a] + work_re[b]), ei = 0.5f * (work_im[a] - work_im[b]);
            const float orr = 0.5f * (work_im[a] + work_im[b]), oi = -0.5f * (work_re[a] - work_re[b]);
            re[k] = er + split_re_[k] * orr - split_im_[k] * oi;
            im[k] = ei + split_re_[k] * oi + split_im_[k] * orr;
        }
    }
}

void Real::inverse_step(std::uint32_t step, const float* re, const float* im, float* out, float* work_re, float* work_im) const noexcept {
    if (step == 0) {
        for (std::uint32_t k = 0; k < m_; ++k) {
            const std::uint32_t b = m_ - k;
            const float er = 0.5f * (re[k] + re[b]), ei = 0.5f * (im[k] - im[b]);
            const float dr = 0.5f * (re[k] - re[b]), di = 0.5f * (im[k] + im[b]);
            const float orr = dr * split_re_[k] + di * split_im_[k];
            const float oi = di * split_re_[k] - dr * split_im_[k];
            work_re[rev_[k]] = er - oi;
            work_im[rev_[k]] = ei + orr;
        }
    } else if (step <= stages_) {
        // swapping the parts turns the forward butterflies into the inverse
        stage(step, work_im, work_re);
    } else {
        const float scale = 1.0f / static_cast<float>(m_);
        for (std::uint32_t i = 0; i < m_; ++i) {
            out[2 * i] = work_re[i] * scale;
            out[2 * i + 1] = work_im[i] * scale;
        }
    }
}

void Real::forward(const float* in, float* re, float* im) noexcept {
    for (std::uint32_t s = 0; s < steps(); ++s) forward_step(s, in, re, im, work_re_.data(), work_im_.data());
}

void Real::inverse(const float* re, const float* im, float* out) noexcept {
    for (std::uint32_t s = 0; s < steps(); ++s) inverse_step(s, re, im, out, work_re_.data(), work_im_.data());
}

}  // namespace jage::audio::fft
