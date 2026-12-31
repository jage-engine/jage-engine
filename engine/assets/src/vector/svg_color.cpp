#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "jage/core/detmath.hpp"
#include "jage/core/saturate.hpp"
#include "svg_internal.hpp"

// CSS Color 4 and 5: colours stay in their written space until the final sRGB RGBA8; no fused multiply-adds.
#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#pragma clang fp contract(off)
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#else
#pragma STDC FP_CONTRACT OFF
#endif

namespace jage::assets::svgx {
namespace {
namespace dm = core::detmath;

constexpr double kPi = 3.14159265358979323846;

char lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
std::string lowered(std::string_view s) { std::string o(s); for (char& c : o) c = lower(c); return o; }
bool iequals(std::string_view a, std::string_view b) { if (a.size() != b.size()) return false; for (std::size_t i = 0; i < a.size(); ++i) if (lower(a[i]) != lower(b[i])) return false; return true; }
bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }
int hex_digit(char c) { if (c >= '0' && c <= '9') return c - '0'; if (c >= 'a' && c <= 'f') return c - 'a' + 10; if (c >= 'A' && c <= 'F') return c - 'A' + 10; return -1; }

// ---- the colour spaces of CSS Color 4
enum class Space : std::uint8_t { Srgb, SrgbLinear, DisplayP3, A98Rgb, ProPhoto, Rec2020, XyzD65, XyzD50, Lab, Lch, Oklab, Oklch, Hsl, Hwb };

struct ColorValue {
    Space space = Space::Srgb;
    double c[3] = {0, 0, 0};
    bool none[3] = {false, false, false};
    double alpha = 1;
    bool none_alpha = false;
};

bool is_polar(Space s) { return s == Space::Lch || s == Space::Oklch || s == Space::Hsl || s == Space::Hwb; }
bool is_rgb_like(Space s) { return s == Space::Srgb || s == Space::SrgbLinear || s == Space::DisplayP3 || s == Space::A98Rgb || s == Space::ProPhoto || s == Space::Rec2020; }

// Color 4 12.4 analogous components; indices: 0-2 rgb, 3-5 xyz, 6 L, 7 chroma/saturation, 8 hue, 9 a, 10 b, 11-12 whiteness/blackness.
int analogous(Space s, int i) {
    if (is_rgb_like(s)) return i;
    switch (s) {
        case Space::XyzD65: case Space::XyzD50: return 3 + i;
        case Space::Lab: case Space::Oklab: return i == 0 ? 6 : i == 1 ? 9 : 10;
        case Space::Lch: case Space::Oklch: return i == 0 ? 6 : i == 1 ? 7 : 8;
        case Space::Hsl: return i == 0 ? 8 : i == 1 ? 7 : 6;
        case Space::Hwb: return i == 0 ? 8 : i == 1 ? 11 : 12;
        default: return -1;
    }
}

// ---- transfer functions and matrices (the sample code of Color 4 section 19, all in double)
double sign_of(double v) { return v < 0 ? -1.0 : 1.0; }
double lin_srgb(double v) { const double a = std::fabs(v); return a <= 0.04045 ? v / 12.92 : sign_of(v) * dm::pow((a + 0.055) / 1.055, 2.4); }
double gam_srgb(double v) { const double a = std::fabs(v); return a > 0.0031308 ? sign_of(v) * (1.055 * dm::pow(a, 1.0 / 2.4) - 0.055) : 12.92 * v; }
double lin_prophoto(double v) { const double a = std::fabs(v); return a <= 16.0 / 512.0 ? v / 16.0 : sign_of(v) * dm::pow(a, 1.8); }
double gam_prophoto(double v) { const double a = std::fabs(v); return a >= 1.0 / 512.0 ? sign_of(v) * dm::pow(a, 1.0 / 1.8) : 16.0 * v; }
double lin_a98(double v) { return sign_of(v) * dm::pow(std::fabs(v), 563.0 / 256.0); }
double gam_a98(double v) { return sign_of(v) * dm::pow(std::fabs(v), 256.0 / 563.0); }
double lin_2020(double v) { return sign_of(v) * dm::pow(std::fabs(v), 2.4); }
double gam_2020(double v) { return sign_of(v) * dm::pow(std::fabs(v), 1.0 / 2.4); }

using Vec3 = double[3];
void mul3(const double m[3][3], const double v[3], double out[3]) {
    const double a = m[0][0] * v[0] + m[0][1] * v[1] + m[0][2] * v[2];
    const double b = m[1][0] * v[0] + m[1][1] * v[1] + m[1][2] * v[2];
    const double c = m[2][0] * v[0] + m[2][1] * v[1] + m[2][2] * v[2];
    out[0] = a; out[1] = b; out[2] = c;
}

const double kSrgbToXyz[3][3] = {{506752.0 / 1228815, 87881.0 / 245763, 12673.0 / 70218}, {87098.0 / 409605, 175762.0 / 245763, 12673.0 / 175545}, {7918.0 / 409605, 87881.0 / 737289, 1001167.0 / 1053270}};
const double kXyzToSrgb[3][3] = {{12831.0 / 3959, -329.0 / 214, -1974.0 / 3959}, {-851781.0 / 878810, 1648619.0 / 878810, 36519.0 / 878810}, {705.0 / 12673, -2585.0 / 12673, 705.0 / 667}};
const double kP3ToXyz[3][3] = {{608311.0 / 1250200, 189793.0 / 714400, 198249.0 / 1000160}, {35783.0 / 156275, 247089.0 / 357200, 198249.0 / 2500400}, {0.0, 32229.0 / 714400, 5220557.0 / 5000800}};
const double kXyzToP3[3][3] = {{446124.0 / 178915, -333277.0 / 357830, -72051.0 / 178915}, {-14852.0 / 17905, 63121.0 / 35810, 423.0 / 17905}, {11844.0 / 330415, -50337.0 / 660830, 316169.0 / 330415}};
const double kProPhotoToXyz50[3][3] = {{0.79776664490064230, 0.13518129740053308, 0.03134773412839220}, {0.28807482881940130, 0.71183523424187300, 0.00008993693872564}, {0.0, 0.0, 0.82510460251046020}};
const double kXyz50ToProPhoto[3][3] = {{1.34578688164715830, -0.25557208737979464, -0.05110186497554526}, {-0.54463070512490190, 1.50824774284514680, 0.02052744743642139}, {0.0, 0.0, 1.21196754563894520}};
const double kA98ToXyz[3][3] = {{573536.0 / 994567, 263643.0 / 1420810, 187206.0 / 994567}, {591459.0 / 1989134, 6239551.0 / 9945670, 374412.0 / 4972835}, {53769.0 / 1989134, 351524.0 / 4972835, 4929758.0 / 4972835}};
const double kXyzToA98[3][3] = {{1829569.0 / 896150, -506331.0 / 896150, -308931.0 / 896150}, {-851781.0 / 878810, 1648619.0 / 878810, 36519.0 / 878810}, {16779.0 / 1248040, -147721.0 / 1248040, 1266979.0 / 1248040}};
const double k2020ToXyz[3][3] = {{63426534.0 / 99577255, 20160776.0 / 139408157, 47086771.0 / 278816314}, {26158966.0 / 99577255, 472592308.0 / 697040785, 8267143.0 / 139408157}, {0.0, 19567812.0 / 697040785, 295819943.0 / 278816314}};
const double kXyzTo2020[3][3] = {{30757411.0 / 17917100, -6372589.0 / 17917100, -4539589.0 / 17917100}, {-19765991.0 / 29648200, 47925759.0 / 29648200, 467509.0 / 29648200}, {792561.0 / 44930125, -1921689.0 / 44930125, 42328811.0 / 44930125}};
const double kD65ToD50[3][3] = {{1.0479297925449969, 0.022946870601609652, -0.05019226628920524}, {0.02962780877005599, 0.9904344267538799, -0.017073799063418826}, {-0.009243040646204504, 0.015055191490298152, 0.7518742814281371}};
const double kD50ToD65[3][3] = {{0.955473421488075, -0.02309845494876471, 0.06325924320057072}, {-0.0283697093338637, 1.0099953980813041, 0.021041441191917323}, {0.012314014864481998, -0.020507649298898964, 1.330365926242124}};
const double kXyzToLms[3][3] = {{0.8190224379967030, 0.3619062600528904, -0.1288737815209879}, {0.0329836539323885, 0.9292868615863434, 0.0361446663506424}, {0.0481771893596242, 0.2642395317527308, 0.6335478284694309}};
const double kLmsToOklab[3][3] = {{0.2104542683093140, 0.7936177747023054, -0.0040720430116193}, {1.9779985324311684, -2.4285922420485799, 0.4505937096174110}, {0.0259040424655478, 0.7827717124575296, -0.8086757549230774}};
const double kLmsToXyz[3][3] = {{1.2268798758459243, -0.5578149944602171, 0.2813910456659647}, {-0.0405757452148008, 1.1122868032803170, -0.0717110580655164}, {-0.0763729366746601, -0.4214933324022432, 1.5869240198367816}};
const double kOklabToLms[3][3] = {{1.0, 0.3963377773761749, 0.2158037573099136}, {1.0, -0.1055613458156586, -0.0638541728258133}, {1.0, -0.0894841775298119, -1.2914855480194092}};

// the D50 reference white of CIE Lab from the x, y chromaticities (3457, 3585)
double white50(int i) { static const double w[3] = {0.3457 / 0.3585, 1.0, (1.0 - 0.3457 - 0.3585) / 0.3585}; return w[i]; }

void xyz50_to_lab(const double x[3], double lab[3]) {
    constexpr double eps = 216.0 / 24389.0, kappa = 24389.0 / 27.0;
    double f[3];
    for (int i = 0; i < 3; ++i) { const double v = x[i] / white50(i); f[i] = v > eps ? dm::cbrt(v) : (kappa * v + 16.0) / 116.0; }
    lab[0] = 116.0 * f[1] - 16.0; lab[1] = 500.0 * (f[0] - f[1]); lab[2] = 200.0 * (f[1] - f[2]);
}
void lab_to_xyz50(const double lab[3], double x[3]) {
    constexpr double eps = 216.0 / 24389.0, kappa = 24389.0 / 27.0;
    const double f1 = (lab[0] + 16.0) / 116.0, f0 = lab[1] / 500.0 + f1, f2 = f1 - lab[2] / 200.0;
    const double x0 = f0 * f0 * f0, x2 = f2 * f2 * f2;
    x[0] = (x0 > eps ? x0 : (116.0 * f0 - 16.0) / kappa) * white50(0);
    x[1] = (lab[0] > kappa * eps ? ((lab[0] + 16.0) / 116.0) * ((lab[0] + 16.0) / 116.0) * ((lab[0] + 16.0) / 116.0) : lab[0] / kappa) * white50(1);
    x[2] = (x2 > eps ? x2 : (116.0 * f2 - 16.0) / kappa) * white50(2);
}
void xyz65_to_oklab(const double x[3], double lab[3]) {
    double lms[3];
    mul3(kXyzToLms, x, lms);
    for (double& v : lms) v = dm::cbrt(v);
    mul3(kLmsToOklab, lms, lab);
}
void oklab_to_xyz65(const double lab[3], double x[3]) {
    double lms[3];
    mul3(kOklabToLms, lab, lms);
    for (double& v : lms) v = v * v * v;
    mul3(kLmsToXyz, lms, x);
}

double hue_of(double a, double b) { double h = dm::atan2(b, a) * 180.0 / kPi; if (h < 0) h += 360.0; return h; }
double norm_hue(double h) { h = h - 360.0 * std::floor(h / 360.0); return h; }

// HSL and HWB to gamma-encoded sRGB (Color 4 section 7.1 and 8.1) and back (the sample code of section 7)
void hsl_to_srgb(double h, double s, double l, double rgb[3]) {  // h in degrees, s and l in 0..1
    h = norm_hue(h);
    const double a = s * std::min(l, 1.0 - l);
    for (int i = 0; i < 3; ++i) {
        const double n = i == 0 ? 0.0 : i == 1 ? 8.0 : 4.0;
        const double k = std::fmod(n + h / 30.0, 12.0);
        rgb[i] = l - a * std::max(-1.0, std::min(std::min(k - 3.0, 9.0 - k), 1.0));
    }
}
void srgb_to_hsl(const double rgb[3], double& h, double& s, double& l) {
    const double r = rgb[0], g = rgb[1], b = rgb[2];
    const double mx = std::max({r, g, b}), mn = std::min({r, g, b});
    double hue = 0, sat = 0;
    const double light = (mn + mx) / 2.0, d = mx - mn;
    if (d != 0) {
        sat = (light == 0.0 || light == 1.0) ? 0.0 : (mx - light) / std::min(light, 1.0 - light);
        if (mx == r) hue = (g - b) / d + (g < b ? 6.0 : 0.0);
        else if (mx == g) hue = (b - r) / d + 2.0;
        else hue = (r - g) / d + 4.0;
        hue = hue * 60.0;
    }
    if (sat < 0) { hue += 180.0; sat = std::fabs(sat); }
    h = norm_hue(hue); s = sat; l = light;
}
void hwb_to_srgb(double h, double w, double b, double rgb[3]) {  // w and b in 0..1
    if (w + b >= 1.0) { const double g = w / (w + b); rgb[0] = rgb[1] = rgb[2] = g; return; }
    hsl_to_srgb(h, 1.0, 0.5, rgb);
    for (int i = 0; i < 3; ++i) rgb[i] = rgb[i] * (1.0 - w - b) + w;
}
void srgb_to_hwb(const double rgb[3], double& h, double& w, double& b) {
    double s, l;
    srgb_to_hsl(rgb, h, s, l);
    w = std::min({rgb[0], rgb[1], rgb[2]});
    b = 1.0 - std::max({rgb[0], rgb[1], rgb[2]});
}

// any space to CIE XYZ relative to D65 (components that are missing count as 0)
void to_xyz65(const ColorValue& v, double xyz[3]) {
    double c[3] = {v.none[0] ? 0.0 : v.c[0], v.none[1] ? 0.0 : v.c[1], v.none[2] ? 0.0 : v.c[2]};
    double lin[3];
    switch (v.space) {
        case Space::Srgb: for (int i = 0; i < 3; ++i) lin[i] = lin_srgb(c[i]); mul3(kSrgbToXyz, lin, xyz); return;
        case Space::SrgbLinear: mul3(kSrgbToXyz, c, xyz); return;
        case Space::DisplayP3: for (int i = 0; i < 3; ++i) lin[i] = lin_srgb(c[i]); mul3(kP3ToXyz, lin, xyz); return;
        case Space::A98Rgb: for (int i = 0; i < 3; ++i) lin[i] = lin_a98(c[i]); mul3(kA98ToXyz, lin, xyz); return;
        case Space::Rec2020: for (int i = 0; i < 3; ++i) lin[i] = lin_2020(c[i]); mul3(k2020ToXyz, lin, xyz); return;
        case Space::ProPhoto: { double x50[3]; for (int i = 0; i < 3; ++i) lin[i] = lin_prophoto(c[i]); mul3(kProPhotoToXyz50, lin, x50); mul3(kD50ToD65, x50, xyz); return; }
        case Space::XyzD65: xyz[0] = c[0]; xyz[1] = c[1]; xyz[2] = c[2]; return;
        case Space::XyzD50: mul3(kD50ToD65, c, xyz); return;
        case Space::Lab: { double x50[3]; lab_to_xyz50(c, x50); mul3(kD50ToD65, x50, xyz); return; }
        case Space::Lch: { double lab[3] = {c[0], c[1] * dm::cos(c[2] * kPi / 180.0), c[1] * dm::sin(c[2] * kPi / 180.0)}, x50[3]; lab_to_xyz50(lab, x50); mul3(kD50ToD65, x50, xyz); return; }
        case Space::Oklab: oklab_to_xyz65(c, xyz); return;
        case Space::Oklch: { const double lab[3] = {c[0], c[1] * dm::cos(c[2] * kPi / 180.0), c[1] * dm::sin(c[2] * kPi / 180.0)}; oklab_to_xyz65(lab, xyz); return; }
        case Space::Hsl: { double rgb[3]; hsl_to_srgb(c[0], c[1], c[2], rgb); for (int i = 0; i < 3; ++i) lin[i] = lin_srgb(rgb[i]); mul3(kSrgbToXyz, lin, xyz); return; }
        case Space::Hwb: { double rgb[3]; hwb_to_srgb(c[0], c[1], c[2], rgb); for (int i = 0; i < 3; ++i) lin[i] = lin_srgb(rgb[i]); mul3(kSrgbToXyz, lin, xyz); return; }
    }
}

constexpr double kLabChromaEps = 0.0015, kOklchChromaEps = 0.000004;

// XYZ D65 to the components of `target`
void from_xyz65(Space target, const double xyz[3], double c[3]) {
    double lin[3];
    switch (target) {
        case Space::Srgb: mul3(kXyzToSrgb, xyz, lin); for (int i = 0; i < 3; ++i) c[i] = gam_srgb(lin[i]); return;
        case Space::SrgbLinear: mul3(kXyzToSrgb, xyz, c); return;
        case Space::DisplayP3: mul3(kXyzToP3, xyz, lin); for (int i = 0; i < 3; ++i) c[i] = gam_srgb(lin[i]); return;
        case Space::A98Rgb: mul3(kXyzToA98, xyz, lin); for (int i = 0; i < 3; ++i) c[i] = gam_a98(lin[i]); return;
        case Space::Rec2020: mul3(kXyzTo2020, xyz, lin); for (int i = 0; i < 3; ++i) c[i] = gam_2020(lin[i]); return;
        case Space::ProPhoto: { double x50[3]; mul3(kD65ToD50, xyz, x50); mul3(kXyz50ToProPhoto, x50, lin); for (int i = 0; i < 3; ++i) c[i] = gam_prophoto(lin[i]); return; }
        case Space::XyzD65: c[0] = xyz[0]; c[1] = xyz[1]; c[2] = xyz[2]; return;
        case Space::XyzD50: mul3(kD65ToD50, xyz, c); return;
        case Space::Lab: { double x50[3]; mul3(kD65ToD50, xyz, x50); xyz50_to_lab(x50, c); return; }
        case Space::Lch: { double x50[3], lab[3]; mul3(kD65ToD50, xyz, x50); xyz50_to_lab(x50, lab); c[0] = lab[0]; c[1] = std::sqrt(lab[1] * lab[1] + lab[2] * lab[2]); c[2] = hue_of(lab[1], lab[2]); return; }
        case Space::Oklab: xyz65_to_oklab(xyz, c); return;
        case Space::Oklch: { double lab[3]; xyz65_to_oklab(xyz, lab); c[0] = lab[0]; c[1] = std::sqrt(lab[1] * lab[1] + lab[2] * lab[2]); c[2] = hue_of(lab[1], lab[2]); return; }
        case Space::Hsl: { double rgb[3]; mul3(kXyzToSrgb, xyz, lin); for (int i = 0; i < 3; ++i) rgb[i] = gam_srgb(lin[i]); srgb_to_hsl(rgb, c[0], c[1], c[2]); return; }
        case Space::Hwb: { double rgb[3]; mul3(kXyzToSrgb, xyz, lin); for (int i = 0; i < 3; ++i) rgb[i] = gam_srgb(lin[i]); srgb_to_hwb(rgb, c[0], c[1], c[2]); return; }
    }
}

// Components that carry no information in a polar space become missing (Color 4 section 12.2 "powerless")
void mark_powerless(ColorValue& v) {
    switch (v.space) {
        case Space::Lch: if (v.c[1] <= kLabChromaEps) v.none[2] = true; break;
        case Space::Oklch: if (v.c[1] <= kOklchChromaEps) v.none[2] = true; break;
        case Space::Hsl: if (v.c[1] <= 1e-9) v.none[0] = true; break;
        case Space::Hwb: if (v.c[1] + v.c[2] >= 1.0 - 1e-9) v.none[0] = true; break;
        default: break;
    }
}

ColorValue convert(const ColorValue& v, Space target) {
    if (v.space == target) return v;
    ColorValue out;
    out.space = target;
    out.alpha = v.alpha; out.none_alpha = v.none_alpha;
    double xyz[3];
    to_xyz65(v, xyz);
    from_xyz65(target, xyz, out.c);
    for (int i = 0; i < 3; ++i) {
        const int cat = analogous(target, i);
        if (cat < 0) continue;
        for (int j = 0; j < 3; ++j) if (v.none[j] && analogous(v.space, j) == cat) out.none[i] = true;
    }
    mark_powerless(out);
    return out;
}

// ---- gamut mapping to sRGB (Color 4 section 14.2.1, the binary search with local MINDE, in OkLCh)
bool in_srgb_gamut(const double rgb[3]) { constexpr double e = 1e-6; return rgb[0] >= -e && rgb[0] <= 1 + e && rgb[1] >= -e && rgb[1] <= 1 + e && rgb[2] >= -e && rgb[2] <= 1 + e; }

void oklch_to_srgb(double l, double c, double h, double rgb[3]) {
    const double lab[3] = {l, c * dm::cos(h * kPi / 180.0), c * dm::sin(h * kPi / 180.0)};
    double xyz[3], lin[3];
    oklab_to_xyz65(lab, xyz);
    mul3(kXyzToSrgb, xyz, lin);
    for (int i = 0; i < 3; ++i) rgb[i] = gam_srgb(lin[i]);
}
double delta_eok(const double a[3], const double b[3]) { const double dl = a[0] - b[0], da = a[1] - b[1], db = a[2] - b[2]; return std::sqrt(dl * dl + da * da + db * db); }
void srgb_to_oklab(const double rgb[3], double lab[3]) {
    double lin[3], xyz[3];
    for (int i = 0; i < 3; ++i) lin[i] = lin_srgb(rgb[i]);
    mul3(kSrgbToXyz, lin, xyz);
    xyz65_to_oklab(xyz, lab);
}

// The colour as gamma-encoded sRGB in 0..1: hsl() and hwb() clamp, every other out-of-gamut colour is gamut mapped.
void to_srgb_in_gamut(const ColorValue& v, double out[3]) {
    const ColorValue s = convert(v, Space::Srgb);
    for (int i = 0; i < 3; ++i) out[i] = s.none[i] ? 0.0 : s.c[i];
    if (v.space == Space::Hsl || v.space == Space::Hwb || in_srgb_gamut(out)) { for (int i = 0; i < 3; ++i) out[i] = std::clamp(out[i], 0.0, 1.0); return; }
    double xyz[3];
    to_xyz65(v, xyz);
    double lab[3];
    xyz65_to_oklab(xyz, lab);
    constexpr double lightness_eps = 1e-7;  // the lightness of a colour written with L = 100% or L = 0% comes back from the conversion within rounding
    if (lab[0] >= 1.0 - lightness_eps) { out[0] = out[1] = out[2] = 1.0; return; }
    if (lab[0] <= lightness_eps) { out[0] = out[1] = out[2] = 0.0; return; }
    const double chroma0 = std::sqrt(lab[1] * lab[1] + lab[2] * lab[2]), hue = hue_of(lab[1], lab[2]);
    constexpr double jnd = 0.02, epsilon = 0.0001;
    double current[3];
    auto clipped_of = [&](double l, double c, double h, double clipped[3], double cur_lab[3]) {
        double rgb[3];
        oklch_to_srgb(l, c, h, rgb);
        for (int i = 0; i < 3; ++i) clipped[i] = std::clamp(rgb[i], 0.0, 1.0);
        cur_lab[0] = l; cur_lab[1] = c * dm::cos(h * kPi / 180.0); cur_lab[2] = c * dm::sin(h * kPi / 180.0);
        double clipped_lab[3];
        srgb_to_oklab(clipped, clipped_lab);
        return delta_eok(clipped_lab, cur_lab);
    };
    double clipped[3], cur_lab[3];
    double e = clipped_of(lab[0], chroma0, hue, clipped, cur_lab);
    if (e < jnd) { for (int i = 0; i < 3; ++i) out[i] = clipped[i]; return; }
    double lo = 0, hi = chroma0;
    bool lo_in_gamut = true;
    int guard = 0;
    while (hi - lo > epsilon && ++guard < 64) {
        const double chroma = (lo + hi) / 2;
        oklch_to_srgb(lab[0], chroma, hue, current);
        if (lo_in_gamut && in_srgb_gamut(current)) { lo = chroma; continue; }
        e = clipped_of(lab[0], chroma, hue, clipped, cur_lab);
        if (e < jnd) {
            if (jnd - e < epsilon) { for (int i = 0; i < 3; ++i) out[i] = clipped[i]; return; }
            lo_in_gamut = false;
            lo = chroma;
        } else hi = chroma;
    }
    for (int i = 0; i < 3; ++i) out[i] = clipped[i];
}

// A channel in 0..1 to 8 bits, rounded towards +infinity (Color 4 section 5.1) with 1e-6 of a step of tolerance.
std::uint32_t byte_up(double v) {
    if (!(v == v)) return 0;  // NaN
    const double x = std::clamp(v * 255.0, 0.0, 255.0);
    return jage::core::saturate_cast<std::uint32_t>(std::ceil(x - 1e-6));
}
std::uint32_t alpha_byte_of(double a) { return a == a ? static_cast<std::uint32_t>(jage::core::saturate_cast<long>(std::round(std::clamp(a, 0.0, 1.0) * 255.0))) : 0u; }

std::uint32_t to_rgba8(const ColorValue& v) {
    double rgb[3];
    to_srgb_in_gamut(v, rgb);
    const double a = v.none_alpha ? 0.0 : v.alpha;
    return (byte_up(rgb[0]) << 24) | (byte_up(rgb[1]) << 16) | (byte_up(rgb[2]) << 8) | alpha_byte_of(a);
}

// ---- the named colours and the system colours

// ---- CSS Color 4 section 6.1: the 148 named colours (sRGB), sorted by name for binary search
struct Named { const char* name; std::uint32_t rgb; };
constexpr Named kNamed[] = {
    {"aliceblue", 0xF0F8FF}, {"antiquewhite", 0xFAEBD7}, {"aqua", 0x00FFFF}, {"aquamarine", 0x7FFFD4},
    {"azure", 0xF0FFFF}, {"beige", 0xF5F5DC}, {"bisque", 0xFFE4C4}, {"black", 0x000000},
    {"blanchedalmond", 0xFFEBCD}, {"blue", 0x0000FF}, {"blueviolet", 0x8A2BE2}, {"brown", 0xA52A2A},
    {"burlywood", 0xDEB887}, {"cadetblue", 0x5F9EA0}, {"chartreuse", 0x7FFF00}, {"chocolate", 0xD2691E},
    {"coral", 0xFF7F50}, {"cornflowerblue", 0x6495ED}, {"cornsilk", 0xFFF8DC}, {"crimson", 0xDC143C},
    {"cyan", 0x00FFFF}, {"darkblue", 0x00008B}, {"darkcyan", 0x008B8B}, {"darkgoldenrod", 0xB8860B},
    {"darkgray", 0xA9A9A9}, {"darkgreen", 0x006400}, {"darkgrey", 0xA9A9A9}, {"darkkhaki", 0xBDB76B},
    {"darkmagenta", 0x8B008B}, {"darkolivegreen", 0x556B2F}, {"darkorange", 0xFF8C00}, {"darkorchid", 0x9932CC},
    {"darkred", 0x8B0000}, {"darksalmon", 0xE9967A}, {"darkseagreen", 0x8FBC8F}, {"darkslateblue", 0x483D8B},
    {"darkslategray", 0x2F4F4F}, {"darkslategrey", 0x2F4F4F}, {"darkturquoise", 0x00CED1},
    {"darkviolet", 0x9400D3}, {"deeppink", 0xFF1493}, {"deepskyblue", 0x00BFFF}, {"dimgray", 0x696969},
    {"dimgrey", 0x696969}, {"dodgerblue", 0x1E90FF}, {"firebrick", 0xB22222}, {"floralwhite", 0xFFFAF0},
    {"forestgreen", 0x228B22}, {"fuchsia", 0xFF00FF}, {"gainsboro", 0xDCDCDC}, {"ghostwhite", 0xF8F8FF},
    {"gold", 0xFFD700}, {"goldenrod", 0xDAA520}, {"gray", 0x808080}, {"green", 0x008000},
    {"greenyellow", 0xADFF2F}, {"grey", 0x808080}, {"honeydew", 0xF0FFF0}, {"hotpink", 0xFF69B4},
    {"indianred", 0xCD5C5C}, {"indigo", 0x4B0082}, {"ivory", 0xFFFFF0}, {"khaki", 0xF0E68C},
    {"lavender", 0xE6E6FA}, {"lavenderblush", 0xFFF0F5}, {"lawngreen", 0x7CFC00}, {"lemonchiffon", 0xFFFACD},
    {"lightblue", 0xADD8E6}, {"lightcoral", 0xF08080}, {"lightcyan", 0xE0FFFF}, {"lightgoldenrodyellow", 0xFAFAD2},
    {"lightgray", 0xD3D3D3}, {"lightgreen", 0x90EE90}, {"lightgrey", 0xD3D3D3}, {"lightpink", 0xFFB6C1},
    {"lightsalmon", 0xFFA07A}, {"lightseagreen", 0x20B2AA}, {"lightskyblue", 0x87CEFA},
    {"lightslategray", 0x778899}, {"lightslategrey", 0x778899}, {"lightsteelblue", 0xB0C4DE},
    {"lightyellow", 0xFFFFE0}, {"lime", 0x00FF00}, {"limegreen", 0x32CD32}, {"linen", 0xFAF0E6},
    {"magenta", 0xFF00FF}, {"maroon", 0x800000}, {"mediumaquamarine", 0x66CDAA}, {"mediumblue", 0x0000CD},
    {"mediumorchid", 0xBA55D3}, {"mediumpurple", 0x9370DB}, {"mediumseagreen", 0x3CB371},
    {"mediumslateblue", 0x7B68EE}, {"mediumspringgreen", 0x00FA9A}, {"mediumturquoise", 0x48D1CC},
    {"mediumvioletred", 0xC71585}, {"midnightblue", 0x191970}, {"mintcream", 0xF5FFFA}, {"mistyrose", 0xFFE4E1},
    {"moccasin", 0xFFE4B5}, {"navajowhite", 0xFFDEAD}, {"navy", 0x000080}, {"oldlace", 0xFDF5E6},
    {"olive", 0x808000}, {"olivedrab", 0x6B8E23}, {"orange", 0xFFA500}, {"orangered", 0xFF4500},
    {"orchid", 0xDA70D6}, {"palegoldenrod", 0xEEE8AA}, {"palegreen", 0x98FB98}, {"paleturquoise", 0xAFEEEE},
    {"palevioletred", 0xDB7093}, {"papayawhip", 0xFFEFD5}, {"peachpuff", 0xFFDAB9}, {"peru", 0xCD853F},
    {"pink", 0xFFC0CB}, {"plum", 0xDDA0DD}, {"powderblue", 0xB0E0E6}, {"purple", 0x800080},
    {"rebeccapurple", 0x663399}, {"red", 0xFF0000}, {"rosybrown", 0xBC8F8F}, {"royalblue", 0x4169E1},
    {"saddlebrown", 0x8B4513}, {"salmon", 0xFA8072}, {"sandybrown", 0xF4A460}, {"seagreen", 0x2E8B57},
    {"seashell", 0xFFF5EE}, {"sienna", 0xA0522D}, {"silver", 0xC0C0C0}, {"skyblue", 0x87CEEB},
    {"slateblue", 0x6A5ACD}, {"slategray", 0x708090}, {"slategrey", 0x708090}, {"snow", 0xFFFAFA},
    {"springgreen", 0x00FF7F}, {"steelblue", 0x4682B4}, {"tan", 0xD2B48C}, {"teal", 0x008080},
    {"thistle", 0xD8BFD8}, {"tomato", 0xFF6347}, {"turquoise", 0x40E0D0}, {"violet", 0xEE82EE},
    {"wheat", 0xF5DEB3}, {"white", 0xFFFFFF}, {"whitesmoke", 0xF5F5F5}, {"yellow", 0xFFFF00},
    {"yellowgreen", 0x9ACD32},
};

// System colours (Color 4 section 6.3): the engine's own table, the light scheme of a typical desktop.
struct SystemColor { const char* name; std::uint32_t rgb; };
constexpr SystemColor kSystem[] = {
    {"accentcolor", 0x0075FF}, {"accentcolortext", 0xFFFFFF}, {"activeborder", 0x767676}, {"activecaption", 0xFFFFFF},
    {"activetext", 0xFF0000}, {"appworkspace", 0xFFFFFF}, {"background", 0xFFFFFF}, {"buttonborder", 0x767676},
    {"buttonface", 0xEFEFEF}, {"buttonhighlight", 0xEFEFEF}, {"buttonshadow", 0xEFEFEF}, {"buttontext", 0x000000},
    {"canvas", 0xFFFFFF}, {"canvastext", 0x000000}, {"captiontext", 0x000000}, {"field", 0xFFFFFF}, {"fieldtext", 0x000000},
    {"graytext", 0x6D6D6D}, {"highlight", 0xB5D5FF}, {"highlighttext", 0x000000}, {"inactiveborder", 0x767676},
    {"inactivecaption", 0xFFFFFF}, {"inactivecaptiontext", 0x6D6D6D}, {"infobackground", 0xFFFFFF}, {"infotext", 0x000000},
    {"linktext", 0x0000EE}, {"mark", 0xFFFF00}, {"marktext", 0x000000}, {"menu", 0xFFFFFF}, {"menutext", 0x000000},
    {"scrollbar", 0xFFFFFF}, {"selecteditem", 0xB5D5FF}, {"selecteditemtext", 0x000000}, {"threeddarkshadow", 0x767676},
    {"threedface", 0xEFEFEF}, {"threedhighlight", 0x767676}, {"threedlightshadow", 0x767676}, {"threedshadow", 0x767676},
    {"visitedtext", 0x551A8B}, {"window", 0xFFFFFF}, {"windowframe", 0x767676}, {"windowtext", 0x000000},
};

ColorValue from_rgba8(std::uint32_t rgba) {
    ColorValue v;
    v.space = Space::Srgb;
    v.c[0] = static_cast<double>(rgba >> 24) / 255.0; v.c[1] = static_cast<double>((rgba >> 16) & 255) / 255.0; v.c[2] = static_cast<double>((rgba >> 8) & 255) / 255.0;
    v.alpha = static_cast<double>(rgba & 255) / 255.0;
    return v;
}

// ---- parsing
struct Component { double value = 0; bool percent = false; bool none = false; std::string unit; };

bool parse_component(std::string_view tok, Component& out) {
    tok = trim(tok);
    out = Component{};
    if (iequals(tok, "none")) { out.none = true; return true; }
    float f = 0;
    const std::size_t n = parse_number(tok, f);
    if (n == 0 || !std::isfinite(f)) return false;
    out.value = static_cast<double>(f);
    const std::string_view rest = tok.substr(n);
    if (rest == "%") { out.percent = true; return true; }
    for (const char c : rest) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) return false;
    out.unit = lowered(rest);
    return true;
}

// Splits a function body. Legacy syntax uses commas; modern syntax uses whitespace and a `/` before the alpha.
bool split_arguments(std::string_view inner, bool& legacy, std::vector<std::string_view>& args) {
    args.clear();
    legacy = inner.find(',') != std::string_view::npos;
    if (legacy) {
        std::size_t start = 0;
        while (true) {
            const std::size_t c = inner.find(',', start);
            args.push_back(trim(inner.substr(start, c == std::string_view::npos ? std::string_view::npos : c - start)));
            if (c == std::string_view::npos) break;
            start = c + 1;
        }
        for (const std::string_view a : args) if (a.empty() || a.find('/') != std::string_view::npos || a.find(' ') != std::string_view::npos) return false;
        return args.size() == 3 || args.size() == 4;
    }
    std::size_t i = 0;
    while (i < inner.size()) {
        while (i < inner.size() && is_ws(inner[i])) ++i;
        if (i >= inner.size()) break;
        if (inner[i] == '/') { args.push_back(inner.substr(i, 1)); ++i; continue; }
        const std::size_t s = i;
        while (i < inner.size() && !is_ws(inner[i]) && inner[i] != '/') ++i;
        args.push_back(inner.substr(s, i - s));
    }
    if (args.size() == 3) return true;
    return args.size() == 5 && args[3] == "/";
}

bool hue_degrees(const Component& c, double& out) {
    out = 0;
    if (c.none) return true;
    if (c.percent) return false;
    if (c.unit.empty() || c.unit == "deg") out = c.value;
    else if (c.unit == "grad") out = c.value * 0.9;
    else if (c.unit == "rad") out = c.value * 180.0 / kPi;
    else if (c.unit == "turn") out = c.value * 360.0;
    else return false;
    return true;
}

// the alpha argument: a number or a percentage, clamped to 0..1, or none
bool alpha_of(const Component& c, ColorValue& v) {
    if (!c.unit.empty()) return false;
    if (c.none) { v.none_alpha = true; return true; }
    v.alpha = std::clamp(c.percent ? c.value / 100.0 : c.value, 0.0, 1.0);
    return true;
}

struct ColorContext { bool has_current = false; std::uint32_t current = 0x000000FF; };
bool parse_value(std::string_view text, const ColorContext& ctx, ColorValue& out, int depth, bool& used_current);

// the arguments of a function with three components and an alpha that may be missing, in the modern syntax (or legacy)
bool three_components(std::string_view inner, bool allow_legacy, Component comp[3], ColorValue& v, bool& legacy) {
    std::vector<std::string_view> args;
    if (!split_arguments(inner, legacy, args)) return false;
    if (legacy && !allow_legacy) return false;
    for (std::size_t k = 0; k < 3; ++k) if (!parse_component(args[k], comp[k])) return false;
    const std::size_t alpha_at = legacy ? 3 : 4;
    if (args.size() > alpha_at) {
        Component a;
        if (!parse_component(args[alpha_at], a) || !alpha_of(a, v)) return false;
    }
    return true;
}

bool parse_rgb_function(std::string_view inner, ColorValue& v) {
    Component c[3];
    bool legacy = false;
    if (!three_components(inner, true, c, v, legacy)) return false;
    for (const Component& x : c) if (!x.unit.empty()) return false;
    if (legacy) {
        if (c[0].none || c[1].none || c[2].none || v.none_alpha) return false;
        if (c[0].percent != c[1].percent || c[1].percent != c[2].percent) return false;
    }
    v.space = Space::Srgb;
    for (int i = 0; i < 3; ++i) {
        v.none[i] = c[i].none;
        const double u = c[i].none ? 0.0 : (c[i].percent ? c[i].value / 100.0 : c[i].value / 255.0);
        v.c[i] = std::clamp(u, 0.0, 1.0);
    }
    return true;
}

bool parse_hsl_function(std::string_view inner, ColorValue& v) {
    Component c[3];
    bool legacy = false;
    if (!three_components(inner, true, c, v, legacy)) return false;
    double hue = 0;
    if (!hue_degrees(c[0], hue)) return false;
    if (!c[1].unit.empty() || !c[2].unit.empty()) return false;
    if (legacy && (c[0].none || !c[1].percent || !c[2].percent || v.none_alpha)) return false;
    v.space = Space::Hsl;
    v.none[0] = c[0].none; v.none[1] = c[1].none; v.none[2] = c[2].none;
    v.c[0] = hue;
    v.c[1] = c[1].none ? 0.0 : std::max(c[1].value, 0.0) / 100.0;  // a negative saturation is clamped at parse time
    v.c[2] = c[2].none ? 0.0 : c[2].value / 100.0;
    return true;
}

bool parse_hwb_function(std::string_view inner, ColorValue& v) {
    Component c[3];
    bool legacy = false;
    if (!three_components(inner, false, c, v, legacy)) return false;
    double hue = 0;
    if (!hue_degrees(c[0], hue) || !c[1].unit.empty() || !c[2].unit.empty()) return false;
    v.space = Space::Hwb;
    for (int i = 0; i < 3; ++i) v.none[i] = c[i].none;
    v.c[0] = hue;
    v.c[1] = c[1].none ? 0.0 : c[1].value / 100.0;
    v.c[2] = c[2].none ? 0.0 : c[2].value / 100.0;
    return true;
}

// lab() and oklab(): lightness, then a and b; `l100` the lightness at 100%, `ab100` the a and b at 100%
bool parse_lab_function(std::string_view inner, Space space, double l_scale, double l_max, double ab100, ColorValue& v) {
    Component c[3];
    bool legacy = false;
    if (!three_components(inner, false, c, v, legacy)) return false;
    for (const Component& x : c) if (!x.unit.empty()) return false;
    v.space = space;
    for (int i = 0; i < 3; ++i) v.none[i] = c[i].none;
    v.c[0] = c[0].none ? 0.0 : std::clamp(c[0].percent ? c[0].value / 100.0 * l_scale : c[0].value, 0.0, l_max);
    for (int i = 1; i < 3; ++i) v.c[i] = c[i].none ? 0.0 : (c[i].percent ? c[i].value / 100.0 * ab100 : c[i].value);
    return true;
}

// lch() and oklch(): lightness, chroma, hue
bool parse_lch_function(std::string_view inner, Space space, double l_scale, double l_max, double c100, ColorValue& v) {
    Component c[3];
    bool legacy = false;
    if (!three_components(inner, false, c, v, legacy)) return false;
    double hue = 0;
    if (!c[0].unit.empty() || !c[1].unit.empty() || !hue_degrees(c[2], hue)) return false;
    v.space = space;
    for (int i = 0; i < 3; ++i) v.none[i] = c[i].none;
    v.c[0] = c[0].none ? 0.0 : std::clamp(c[0].percent ? c[0].value / 100.0 * l_scale : c[0].value, 0.0, l_max);
    v.c[1] = c[1].none ? 0.0 : std::max(0.0, c[1].percent ? c[1].value / 100.0 * c100 : c[1].value);
    v.c[2] = hue;
    return true;
}

bool space_by_name(std::string_view name, bool for_color_function, Space& out) {
    const std::string n = lowered(name);
    if (n == "srgb") out = Space::Srgb;
    else if (n == "srgb-linear") out = Space::SrgbLinear;
    else if (n == "display-p3") out = Space::DisplayP3;
    else if (n == "a98-rgb") out = Space::A98Rgb;
    else if (n == "prophoto-rgb") out = Space::ProPhoto;
    else if (n == "rec2020") out = Space::Rec2020;
    else if (n == "xyz" || n == "xyz-d65") out = Space::XyzD65;
    else if (n == "xyz-d50") out = Space::XyzD50;
    else if (!for_color_function && n == "lab") out = Space::Lab;
    else if (!for_color_function && n == "lch") out = Space::Lch;
    else if (!for_color_function && n == "oklab") out = Space::Oklab;
    else if (!for_color_function && n == "oklch") out = Space::Oklch;
    else if (!for_color_function && n == "hsl") out = Space::Hsl;
    else if (!for_color_function && n == "hwb") out = Space::Hwb;
    else return false;
    return true;
}

// color(<space> c1 c2 c3 [/ alpha])
bool parse_color_function(std::string_view inner, ColorValue& v) {
    inner = trim(inner);
    std::size_t sp = 0;
    while (sp < inner.size() && !is_ws(inner[sp])) ++sp;
    Space space;
    if (!space_by_name(inner.substr(0, sp), true, space)) return false;
    Component c[3];
    bool legacy = false;
    if (!three_components(inner.substr(sp), false, c, v, legacy)) return false;
    v.space = space;
    for (int i = 0; i < 3; ++i) {
        if (!c[i].unit.empty()) return false;
        v.none[i] = c[i].none;
        v.c[i] = c[i].none ? 0.0 : (c[i].percent ? c[i].value / 100.0 : c[i].value);
    }
    return true;
}

// Splits at the top-level commas (outside parentheses) of a function body
bool split_commas(std::string_view s, std::vector<std::string_view>& out) {
    out.clear();
    int depth = 0;
    std::size_t start = 0;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '(') ++depth;
        else if (s[i] == ')') { if (--depth < 0) return false; }
        else if (s[i] == ',' && depth == 0) { out.push_back(trim(s.substr(start, i - start))); start = i + 1; }
    }
    if (depth != 0) return false;
    out.push_back(trim(s.substr(start)));
    return true;
}

// whitespace separated words outside parentheses
std::vector<std::string_view> split_words(std::string_view s) {
    std::vector<std::string_view> out;
    int depth = 0;
    std::size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && is_ws(s[i])) ++i;
        if (i >= s.size()) break;
        const std::size_t st = i;
        for (; i < s.size(); ++i) {
            if (s[i] == '(') ++depth;
            else if (s[i] == ')') --depth;
            else if (is_ws(s[i]) && depth <= 0) break;
        }
        out.push_back(s.substr(st, i - st));
    }
    return out;
}

enum class HueMethod : std::uint8_t { Shorter, Longer, Increasing, Decreasing };

ColorValue mix_pair(const ColorValue& a_in, const ColorValue& b_in, double t, Space sp, HueMethod method) {
    ColorValue a = convert(a_in, sp), b = convert(b_in, sp);
    ColorValue out;
    out.space = sp;
    // a component missing in one colour takes the value of the other (Color 4 section 13.3); missing in both stays missing
    for (int i = 0; i < 3; ++i) {
        if (a.none[i] && !b.none[i]) { a.c[i] = b.c[i]; a.none[i] = false; }
        else if (b.none[i] && !a.none[i]) { b.c[i] = a.c[i]; b.none[i] = false; }
        out.none[i] = a.none[i] && b.none[i];
    }
    if (a.none_alpha && !b.none_alpha) { a.alpha = b.alpha; a.none_alpha = false; }
    else if (b.none_alpha && !a.none_alpha) { b.alpha = a.alpha; b.none_alpha = false; }
    out.none_alpha = a.none_alpha && b.none_alpha;
    const double aa = a.none_alpha ? 1.0 : a.alpha, ab = b.none_alpha ? 1.0 : b.alpha;
    const int hue_index = (sp == Space::Lch || sp == Space::Oklch) ? 2 : (sp == Space::Hsl || sp == Space::Hwb) ? 0 : -1;
    const double alpha = (1.0 - t) * aa + t * ab;
    for (int i = 0; i < 3; ++i) {
        if (i == hue_index) {
            double h1 = norm_hue(a.c[i]), h2 = norm_hue(b.c[i]);
            const double d = h2 - h1;
            switch (method) {
                case HueMethod::Shorter: if (d > 180.0) h1 += 360.0; else if (d < -180.0) h2 += 360.0; break;
                case HueMethod::Longer: if (d > 0.0 && d < 180.0) h1 += 360.0; else if (d > -180.0 && d <= 0.0) h2 += 360.0; break;
                case HueMethod::Increasing: if (h2 < h1) h2 += 360.0; break;
                case HueMethod::Decreasing: if (h1 < h2) h1 += 360.0; break;
            }
            out.c[i] = (1.0 - t) * h1 + t * h2;
        } else {
            const double pa = a.c[i] * aa, pb = b.c[i] * ab;  // premultiplied (Color 4 section 13.4)
            const double p = (1.0 - t) * pa + t * pb;
            out.c[i] = alpha != 0.0 ? p / alpha : p;
        }
    }
    out.alpha = alpha;
    return out;
}

bool parse_color_mix(std::string_view inner, const ColorContext& ctx, ColorValue& out, int depth, bool& used_current) {
    std::vector<std::string_view> parts;
    if (!split_commas(inner, parts) || parts.empty()) return false;
    Space sp = Space::Oklab;
    HueMethod method = HueMethod::Shorter;
    std::size_t first = 0;
    {
        const std::vector<std::string_view> w = split_words(parts[0]);
        if (!w.empty() && iequals(w[0], "in")) {
            if (w.size() < 2 || !space_by_name(w[1], false, sp)) return false;
            if (w.size() == 4) {
                if (!is_polar(sp) || !iequals(w[3], "hue")) return false;
                if (iequals(w[2], "shorter")) method = HueMethod::Shorter; else if (iequals(w[2], "longer")) method = HueMethod::Longer;
                else if (iequals(w[2], "increasing")) method = HueMethod::Increasing; else if (iequals(w[2], "decreasing")) method = HueMethod::Decreasing;
                else return false;
            } else if (w.size() != 2) return false;
            first = 1;
        }
    }
    if (parts.size() <= first) return false;
    struct Item { ColorValue color; double pct = -1; };
    std::vector<Item> items;
    for (std::size_t k = first; k < parts.size(); ++k) {
        if (items.size() >= 32) return false;
        Item item;
        std::string colour_text;
        bool have_pct = false;
        for (const std::string_view w : split_words(parts[k])) {
            if (!w.empty() && w.back() == '%' && w.find('(') == std::string_view::npos) {
                float f = 0;
                const std::size_t n = parse_number(w, f);
                if (have_pct || n == 0 || n + 1 != w.size() || !(f >= 0.0f && f <= 100.0f)) return false;  // percentages are 0% to 100%
                item.pct = static_cast<double>(f);
                have_pct = true;
            } else { if (!colour_text.empty()) colour_text += ' '; colour_text += std::string(w); }
        }
        if (colour_text.empty() || !parse_value(colour_text, ctx, item.color, depth + 1, used_current)) return false;
        items.push_back(item);
    }
    // normalise the mix percentages (CSS Values 5), forced: they end up summing to 100% and the shortfall is alpha
    double sum = 0;
    int missing = 0;
    for (const Item& it : items) { if (it.pct < 0) ++missing; else sum += it.pct; }
    if (missing == static_cast<int>(items.size())) for (Item& it : items) it.pct = 100.0 / static_cast<double>(items.size());
    else if (missing > 0) { const double each = std::max(0.0, 100.0 - sum) / static_cast<double>(missing); for (Item& it : items) if (it.pct < 0) it.pct = each; }
    double total = 0;
    for (const Item& it : items) total += it.pct;
    double alpha_mult = 1.0;
    if (!(total > 0)) { for (Item& it : items) it.pct = 100.0 / static_cast<double>(items.size()); total = 100.0; }
    else { if (total < 100.0) alpha_mult = total / 100.0; for (Item& it : items) it.pct = it.pct / total * 100.0; }
    ColorValue acc = convert(items[0].color, sp);
    double accp = items[0].pct;
    for (std::size_t k = 1; k < items.size(); ++k) {
        const double comb = accp + items[k].pct;
        acc = mix_pair(acc, items[k].color, comb > 0 ? items[k].pct / comb : 0.5, sp, method);
        accp = comb;
    }
    if (acc.none_alpha) acc.none_alpha = true; else acc.alpha *= alpha_mult;
    out = acc;
    return true;
}

bool parse_value(std::string_view text, const ColorContext& ctx, ColorValue& out, int depth, bool& used_current) {
    text = trim(text);
    if (text.empty() || depth > 8 || (depth > 0 && !stack_has(kConditionLevelBytes))) return false;
    out = ColorValue{};
    if (text[0] == '#') {
        const std::string_view h = text.substr(1);
        if (h.size() != 3 && h.size() != 4 && h.size() != 6 && h.size() != 8) return false;
        unsigned d[8];
        for (std::size_t i = 0; i < h.size(); ++i) { const int v = hex_digit(h[i]); if (v < 0) return false; d[i] = static_cast<unsigned>(v); }
        unsigned r, g, b, a = 255;
        if (h.size() <= 4) { r = d[0] * 17; g = d[1] * 17; b = d[2] * 17; if (h.size() == 4) a = d[3] * 17; }
        else { r = d[0] * 16 + d[1]; g = d[2] * 16 + d[3]; b = d[4] * 16 + d[5]; if (h.size() == 8) a = d[6] * 16 + d[7]; }
        out = from_rgba8((r << 24) | (g << 16) | (b << 8) | a);
        return true;
    }
    const std::size_t open = text.find('(');
    if (open != std::string_view::npos) {
        if (text.back() != ')') return false;
        const std::string name = lowered(text.substr(0, open));
        const std::string_view inner = text.substr(open + 1, text.size() - open - 2);
        if (name == "color-mix") return parse_color_mix(inner, ctx, out, depth, used_current);
        if (name == "light-dark") {
            std::vector<std::string_view> parts;
            if (!split_commas(inner, parts) || parts.size() != 2) return false;
            ColorValue second;
            return parse_value(parts[0], ctx, out, depth + 1, used_current) && parse_value(parts[1], ctx, second, depth + 1, used_current);
        }
        if (inner.find('(') != std::string_view::npos || inner.find(')') != std::string_view::npos) return false;
        if (name == "rgb" || name == "rgba") return parse_rgb_function(inner, out);
        if (name == "hsl" || name == "hsla") return parse_hsl_function(inner, out);
        if (name == "hwb") return parse_hwb_function(inner, out);
        if (name == "lab") return parse_lab_function(inner, Space::Lab, 100.0, 100.0, 125.0, out);
        if (name == "lch") return parse_lch_function(inner, Space::Lch, 100.0, 100.0, 150.0, out);
        if (name == "oklab") return parse_lab_function(inner, Space::Oklab, 1.0, 1.0, 0.4, out);
        if (name == "oklch") return parse_lch_function(inner, Space::Oklch, 1.0, 1.0, 0.4, out);
        if (name == "color") return parse_color_function(inner, out);
        return false;
    }
    const std::string key = lowered(text);
    if (key == "transparent") { out = from_rgba8(0); return true; }
    if (key == "currentcolor") {
        if (ctx.has_current) { out = from_rgba8(ctx.current); used_current = true; }
        else { out = from_rgba8(0x000000FF); used_current = true; }
        return true;
    }
    const Named* end = kNamed + sizeof(kNamed) / sizeof(kNamed[0]);
    const Named* it = std::lower_bound(kNamed, end, key, [](const Named& n, const std::string& k) { return std::strcmp(n.name, k.c_str()) < 0; });
    if (it != end && key == it->name) { out = from_rgba8((it->rgb << 8) | 0xFFu); return true; }
    const SystemColor* send = kSystem + sizeof(kSystem) / sizeof(kSystem[0]);
    const SystemColor* sit = std::lower_bound(kSystem, send, key, [](const SystemColor& n, const std::string& k) { return std::strcmp(n.name, k.c_str()) < 0; });
    if (sit != send && key == sit->name) { out = from_rgba8((sit->rgb << 8) | 0xFFu); return true; }
    return false;
}

}  // namespace

bool parse_css_color(std::string_view text, CssColor& out) {
    text = trim(text);
    if (text.empty()) return false;
    if (iequals(text, "currentcolor")) { out = CssColor{0x000000FF, true, {}}; return true; }
    ColorValue v;
    bool used_current = false;
    if (!parse_value(text, ColorContext{}, v, 0, used_current)) return false;
    out = CssColor{to_rgba8(v), false, used_current ? std::string(text) : std::string()};
    return true;
}

std::uint32_t resolve_css_color(const CssColor& c, std::uint32_t current_rgba) {
    if (c.current) return current_rgba;
    if (c.expr.empty()) return c.rgba;
    ColorValue v;
    bool used_current = false;
    ColorContext ctx;
    ctx.has_current = true; ctx.current = current_rgba;
    if (!parse_value(c.expr, ctx, v, 0, used_current)) return c.rgba;
    return to_rgba8(v);
}

}  // namespace jage::assets::svgx
