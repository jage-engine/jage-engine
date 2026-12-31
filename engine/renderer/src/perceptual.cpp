// source: w3c2026, sharma2005, wang2004, own, manual 15 "The perceptual metric"
#include "jage/renderer/perceptual.hpp"
#include "jage/renderer/project_assets.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace jage::renderer {
namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr std::size_t kWindow = 11;
constexpr double kSigma = 1.5;

double srgb_to_linear(double c) noexcept { return c <= 0.04045 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4); }
double lab_f(double t) noexcept { return t > 216.0 / 24389.0 ? std::cbrt(t) : (24389.0 / 27.0 * t + 16.0) / 116.0; }
double radians(double degrees) noexcept { return degrees * kPi / 180.0; }
double degrees_of(double radians_) noexcept { return radians_ * 180.0 / kPi; }

std::array<double, kWindow> gaussian_window() noexcept {
    std::array<double, kWindow> w{};
    double sum = 0;
    for (std::size_t i = 0; i < kWindow; ++i) {
        const double d = static_cast<double>(i) - static_cast<double>(kWindow - 1) / 2.0;
        w[i] = std::exp(-d * d / (2 * kSigma * kSigma));
        sum += w[i];
    }
    for (double& v : w) v /= sum;
    return w;
}

// the separable Gaussian window over every position where it fits inside the image
std::vector<double> valid_blur(const std::vector<double>& in, std::size_t width, std::size_t height, const std::array<double, kWindow>& w) {
    const std::size_t ow = width - (kWindow - 1), oh = height - (kWindow - 1);
    std::vector<double> rows(ow * height), out(ow * oh);
    for (std::size_t y = 0; y < height; ++y)
        for (std::size_t x = 0; x < ow; ++x) {
            double s = 0;
            for (std::size_t k = 0; k < kWindow; ++k) s += w[k] * in[y * width + x + k];
            rows[y * ow + x] = s;
        }
    for (std::size_t y = 0; y < oh; ++y)
        for (std::size_t x = 0; x < ow; ++x) {
            double s = 0;
            for (std::size_t k = 0; k < kWindow; ++k) s += w[k] * rows[(y + k) * ow + x];
            out[y * ow + x] = s;
        }
    return out;
}

double mean_ssim_of_luma(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b, std::size_t width, std::size_t height) {
    const std::size_t n = width * height;
    std::vector<double> x(n), y(n), xx(n), yy(n), xy(n);
    for (std::size_t i = 0; i < n; ++i) {
        const double lx = 0.2126 * a[i * 4] + 0.7152 * a[i * 4 + 1] + 0.0722 * a[i * 4 + 2];
        const double ly = 0.2126 * b[i * 4] + 0.7152 * b[i * 4 + 1] + 0.0722 * b[i * 4 + 2];
        x[i] = lx; y[i] = ly; xx[i] = lx * lx; yy[i] = ly * ly; xy[i] = lx * ly;
    }
    const std::array<double, kWindow> w = gaussian_window();
    const std::vector<double> mx = valid_blur(x, width, height, w), my = valid_blur(y, width, height, w), sxx = valid_blur(xx, width, height, w), syy = valid_blur(yy, width, height, w), sxy = valid_blur(xy, width, height, w);
    const double c1 = (0.01 * 255) * (0.01 * 255), c2 = (0.03 * 255) * (0.03 * 255);
    double sum = 0;
    for (std::size_t i = 0; i < mx.size(); ++i) {
        const double vx = sxx[i] - mx[i] * mx[i], vy = syy[i] - my[i] * my[i], cov = sxy[i] - mx[i] * my[i];
        sum += ((2 * mx[i] * my[i] + c1) * (2 * cov + c2)) / ((mx[i] * mx[i] + my[i] * my[i] + c1) * (vx + vy + c2));
    }
    return sum / static_cast<double>(mx.size());
}
}  // namespace

Lab srgb8_to_lab(std::uint8_t r, std::uint8_t g, std::uint8_t b) noexcept {
    const double lr = srgb_to_linear(r / 255.0), lg = srgb_to_linear(g / 255.0), lb = srgb_to_linear(b / 255.0);
    const double x = 0.4124564 * lr + 0.3575761 * lg + 0.1804375 * lb;
    const double y = 0.2126729 * lr + 0.7151522 * lg + 0.0721750 * lb;
    const double z = 0.0193339 * lr + 0.1191920 * lg + 0.9503041 * lb;
    const double fx = lab_f(x / 0.95047), fy = lab_f(y), fz = lab_f(z / 1.08883);
    return {116 * fy - 16, 500 * (fx - fy), 200 * (fy - fz)};
}

double delta_e_2000(const Lab& x, const Lab& y) noexcept {
    const double c1 = std::hypot(x.a, x.b), c2 = std::hypot(y.a, y.b), cbar = (c1 + c2) / 2;
    const double cbar7 = std::pow(cbar, 7), g = 0.5 * (1 - std::sqrt(cbar7 / (cbar7 + std::pow(25.0, 7))));
    const double a1 = (1 + g) * x.a, a2 = (1 + g) * y.a;
    const double cp1 = std::hypot(a1, x.b), cp2 = std::hypot(a2, y.b);
    auto hue = [](double b, double a) { const double h = (b == 0 && a == 0) ? 0.0 : degrees_of(std::atan2(b, a)); return h < 0 ? h + 360 : h; };
    const double hp1 = hue(x.b, a1), hp2 = hue(y.b, a2);
    const double dl = y.l - x.l, dc = cp2 - cp1;
    double dh = 0;
    if (cp1 * cp2 != 0) {
        dh = hp2 - hp1;
        if (dh > 180) dh -= 360;
        else if (dh < -180) dh += 360;
    }
    const double dH = 2 * std::sqrt(cp1 * cp2) * std::sin(radians(dh) / 2);
    const double lbar = (x.l + y.l) / 2, cpbar = (cp1 + cp2) / 2;
    double hbar = hp1 + hp2;
    if (cp1 * cp2 != 0) {
        if (std::abs(hp1 - hp2) <= 180) hbar /= 2;
        else hbar = (hp1 + hp2 < 360) ? (hbar + 360) / 2 : (hbar - 360) / 2;
    }
    const double t = 1 - 0.17 * std::cos(radians(hbar - 30)) + 0.24 * std::cos(radians(2 * hbar)) + 0.32 * std::cos(radians(3 * hbar + 6)) - 0.20 * std::cos(radians(4 * hbar - 63));
    const double dtheta = 30 * std::exp(-((hbar - 275) / 25) * ((hbar - 275) / 25));
    const double cpbar7 = std::pow(cpbar, 7), rc = 2 * std::sqrt(cpbar7 / (cpbar7 + std::pow(25.0, 7)));
    const double l50 = (lbar - 50) * (lbar - 50);
    const double sl = 1 + 0.015 * l50 / std::sqrt(20 + l50), sc = 1 + 0.045 * cpbar, sh = 1 + 0.015 * cpbar * t;
    const double rt = -std::sin(radians(2 * dtheta)) * rc;
    const double tl = dl / sl, tc = dc / sc, th = dH / sh;
    return std::sqrt(tl * tl + tc * tc + th * th + rt * tc * th);
}

double delta_e_2000_srgb8(std::span<const std::uint8_t, 3> x, std::span<const std::uint8_t, 3> y) noexcept {
    return delta_e_2000(srgb8_to_lab(x[0], x[1], x[2]), srgb8_to_lab(y[0], y[1], y[2]));
}

PerceptualDifference perceptual_difference(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b, std::uint32_t width, std::uint32_t height) {
    PerceptualDifference d;
    const std::size_t n = static_cast<std::size_t>(width) * height;
    if (a.size() != n * 4 || b.size() != n * 4 || width < kWindow || height < kWindow) { d.delta_e_mean = d.delta_e_max = 100; d.delta_e_over = 1; return d; }
    d.mssim = mean_ssim_of_luma(a, b, width, height);
    double sum = 0;
    std::size_t over = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const double e = (a[i * 4] == b[i * 4] && a[i * 4 + 1] == b[i * 4 + 1] && a[i * 4 + 2] == b[i * 4 + 2]) ? 0.0 : delta_e_2000(srgb8_to_lab(a[i * 4], a[i * 4 + 1], a[i * 4 + 2]), srgb8_to_lab(b[i * 4], b[i * 4 + 1], b[i * 4 + 2]));
        sum += e;
        d.delta_e_max = std::max(d.delta_e_max, e);
        if (e > kVisibleDeltaE) ++over;
    }
    d.delta_e_mean = sum / static_cast<double>(n);
    d.delta_e_over = static_cast<double>(over) / static_cast<double>(n);
    return d;
}

ImageDifference image_difference(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b, std::uint32_t threshold) {
    ImageDifference d;
    if (a.size() != b.size() || a.size() % 4 != 0 || a.empty()) { d.max = 255; d.mean = 255; d.over = 1; return d; }
    std::uint64_t sum = 0, over = 0;
    const std::size_t n = a.size() / 4;
    for (std::size_t i = 0; i < n; ++i) {
        std::uint32_t worst = 0;
        for (std::size_t k = 0; k < 3; ++k) {
            const std::uint32_t e = static_cast<std::uint32_t>(std::abs(static_cast<int>(a[i * 4 + k]) - static_cast<int>(b[i * 4 + k])));
            sum += e;
            worst = std::max(worst, e);
        }
        d.max = std::max(d.max, worst);
        if (worst > threshold) ++over;
    }
    d.mean = static_cast<double>(sum) / static_cast<double>(n * 3);
    d.over = static_cast<double>(over) / static_cast<double>(n);
    return d;
}

std::size_t count_magenta(std::span<const std::uint8_t> rgba) {
    std::size_t n = 0;
    for (std::size_t i = 0; i + 3 < rgba.size(); i += 4) if (rgba[i] >= 250 && rgba[i + 1] <= 5 && rgba[i + 2] >= 250) ++n;
    return n;
}

}  // namespace jage::renderer
