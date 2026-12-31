// water.fall_shapes: the drawn water's own shader functions called on the CPU (manual 37, "Waterfalls"): its sizes are metres and seconds
// of the world at every height, it thins as it gains speed, and its spray goes by what the water brings down. No graphics card.
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

#include <slang-com-ptr.h>
#include <slang.h>

#include "jage/platform/file.hpp"
#include "jage/test/test.hpp"

namespace {
using Pattern = float (*)(int, float, float, float, float);
using SheetOf = float (*)(int, float, float, float, float, float, float);
using PieceOf = float (*)(int, int, float, float);
using CoverOf = float (*)(int, float, float, float, float, float, float, float);
using MarkOf = float (*)(int, int, float);
using FourOf = float (*)(float, float, float, float);
using PoolOf = float (*)(int, int, float, float, float, float);

// the shader's functions as machine code of this process
struct Shapes {
    Slang::ComPtr<slang::IGlobalSession> global;
    Slang::ComPtr<slang::ISession> session;
    Slang::ComPtr<ISlangSharedLibrary> code;
    Pattern pattern = nullptr;
    SheetOf sheet = nullptr;
    PieceOf piece = nullptr;
    CoverOf cover = nullptr;
    MarkOf mark = nullptr;
    FourOf drops = nullptr, shade = nullptr, transmission = nullptr;
    PoolOf pool = nullptr;
    bool compiler_missing = false;

    bool available() const {
        if (compiler_missing) jage::test::skip("the waterfall shader needs a host C++ compiler (Slang E52002)");
        return !compiler_missing;
    }
};
const Shapes& shapes() {
    static const Shapes made = [] {
        Shapes s;
        const auto say = [](slang::IBlob* text) { if (text != nullptr) std::printf("%s\n", static_cast<const char*>(text->getBufferPointer())); };
        if (SLANG_FAILED(slang::createGlobalSession(s.global.writeRef()))) return s;
        const char* library = std::getenv("JAGE_SHADER_LIBRARY");
        const std::string root = library != nullptr ? library : "";
        const std::array<std::string, 3> folders{root, root + "/rhi", root + "/renderer"};
        std::array<const char*, 3> paths{};
        for (std::size_t i = 0; i < folders.size(); ++i) paths[i] = folders[i].c_str();
        slang::TargetDesc target;
        target.format = SLANG_SHADER_HOST_CALLABLE;
        target.flags = SLANG_TARGET_FLAG_GENERATE_WHOLE_PROGRAM;
        slang::SessionDesc desc;
        desc.targets = &target;
        desc.targetCount = 1;
        desc.searchPaths = paths.data();
        desc.searchPathCount = static_cast<SlangInt>(paths.size());
        if (SLANG_FAILED(s.global->createSession(desc, s.session.writeRef()))) return s;
        std::string text;
        if (!jage::platform::read_text(JAGE_FALL_SHAPES, text)) return s;
        Slang::ComPtr<slang::IBlob> said;
        slang::IModule* module = s.session->loadModuleFromSourceString("fall_shapes", JAGE_FALL_SHAPES, text.c_str(), said.writeRef());
        say(said);
        if (module == nullptr) return s;
        Slang::ComPtr<slang::IComponentType> linked;
        if (SLANG_FAILED(module->link(linked.writeRef(), said.writeRef()))) { say(said); return s; }
        Slang::ComPtr<slang::IComponentType2> whole;
        if (SLANG_FAILED(linked->queryInterface(SLANG_IID_PPV_ARGS(whole.writeRef())))) return s;
        if (const SlangResult made_code = whole->getTargetHostCallable(0, s.code.writeRef(), said.writeRef()); SLANG_FAILED(made_code)) {
            if (said != nullptr) {
                const std::string_view diagnostic(static_cast<const char*>(said->getBufferPointer()), said->getBufferSize());
                s.compiler_missing = diagnostic.contains("error[E52002]");
            }
            if (!s.compiler_missing) std::printf("the shader's functions did not become machine code (%#x)\n", static_cast<unsigned>(made_code));
            say(said);
            return s;
        }
        s.pattern = reinterpret_cast<Pattern>(s.code->findFuncByName("fall_pattern"));
        s.sheet = reinterpret_cast<SheetOf>(s.code->findFuncByName("fall_sheet"));
        s.piece = reinterpret_cast<PieceOf>(s.code->findFuncByName("fall_piece"));
        s.cover = reinterpret_cast<CoverOf>(s.code->findFuncByName("fall_cover"));
        s.mark = reinterpret_cast<MarkOf>(s.code->findFuncByName("fall_mark"));
        s.drops = reinterpret_cast<FourOf>(s.code->findFuncByName("fall_drops_at"));
        s.shade = reinterpret_cast<FourOf>(s.code->findFuncByName("fall_shade"));
        s.transmission = reinterpret_cast<FourOf>(s.code->findFuncByName("fall_transmission"));
        s.pool = reinterpret_cast<PoolOf>(s.code->findFuncByName("fall_pool"));
        return s;
    }();
    return made;
}
// free fall from a level edge
double speed_at(double fallen, double launch = 1.5) { return std::sqrt(launch * launch + 2 * 9.81 * fallen); }
double age_at(double fallen) { return std::sqrt(2 * fallen / 9.81); }
}  // namespace

// Bug: the pattern was drawn out with the water, so a high fall looked like a small jet enlarged.
JAGE_TEST(fall_shapes, a_strand_and_a_clump_have_the_same_metres_at_every_height) {
    const Shapes& s = shapes();
    if (!s.available()) return;
    JAGE_CHECK(s.pattern != nullptr);
    if (s.pattern == nullptr) return;
    // metres between two places at which the pattern goes through its mean, over sixteen lines
    const auto metres = [&](int kind, double fallen, bool down) {
        std::uint32_t turns = 0;
        const double speed = speed_at(fallen), age = age_at(fallen), length = down ? 160 : 40;
        constexpr int kSteps = 6000, kLines = 16;
        for (int line = 0; line < kLines; ++line) {
            bool last = false;
            for (int i = 0; i < kSteps; ++i) {
                const double at = length * i / kSteps, across = down ? 3.1 * line : at, seconds = age + (down ? at / speed : 0.37 * line);
                const bool up = s.pattern(kind, static_cast<float>(across), static_cast<float>(seconds), static_cast<float>(speed), 20.0f) > 0;
                turns += i > 0 && up != last ? 1u : 0u;
                last = up;
            }
        }
        return kLines * length / std::max(turns, 1u);
    };
    // its pace goes by twos, so a size keeps within a half of itself; drawn out with the water it would be 3.1 and 5.1 times as long
    for (const int kind : {0, 1})
        for (const bool down : {true, false}) {
            const double low = metres(kind, 3, down), high = metres(kind, 30, down), highest = metres(kind, 80, down);
            std::printf("    %s %s: %.3f m after 3 m, %.3f m after 30 m, %.3f m after 80 m\n", kind == 0 ? "strands" : "clumps", down ? "down" : "across", low, high, highest);
            JAGE_CHECK(high / low > 0.6 && high / low < 1.7 && highest / low > 0.6 && highest / low < 1.7);
        }
}

// What stands `fallen` metres down is, a moment later, where gravity has taken that water.
JAGE_TEST(fall_shapes, the_pattern_goes_down_with_its_water) {
    const Shapes& s = shapes();
    if (!s.available()) return;
    JAGE_CHECK(s.pattern != nullptr);
    if (s.pattern == nullptr) return;
    double apart = 0, spread = 0;
    for (int i = 0; i < 400; ++i) {
        const float across = 0.031f * static_cast<float>(i), age = static_cast<float>(age_at(14)), speed = static_cast<float>(speed_at(14));
        const double here = static_cast<double>(s.pattern(0, across, age, speed, 30)), later = static_cast<double>(s.pattern(0, across, age + 0.1f, speed, 30.1f)), still = static_cast<double>(s.pattern(0, across, age, speed, 30.1f));
        apart += (here - later) * (here - later);
        spread += (here - still) * (here - still);
    }
    std::printf("    a tenth of a second on: %.6f from its own water, %.4f from the place it left\n", std::sqrt(apart / 400), std::sqrt(spread / 400));
    JAGE_CHECK(apart < 1e-4 * spread && spread > 0.1);
}

// The sheet of 0.45 m2/s is one film at first, white strands after some metres, in pieces after its whole length; twice the water holds longer.
JAGE_TEST(fall_shapes, a_sheet_comes_apart_where_it_has_become_thin) {
    const Shapes& s = shapes();
    if (!s.available()) return;
    JAGE_CHECK(s.sheet != nullptr);
    if (s.sheet == nullptr) return;
    const auto breaks = [](double discharge) { return discharge / speed_at(6 * std::pow(discharge, 0.32)); };
    const auto mean = [&](int what, double fallen, double discharge) {
        double sum = 0;
        for (int i = 0; i < 600; ++i) sum += static_cast<double>(s.sheet(what, 0.013f * static_cast<float>(i), static_cast<float>(age_at(fallen) + 0.0011 * i), static_cast<float>(speed_at(fallen)), static_cast<float>(discharge), static_cast<float>(breaks(discharge)), 12));
        return sum / 600;
    };
    for (const double fallen : {0.4, 2.0, 8.0, 28.0}) std::printf("    %4.1f m down: film %.2f, white %.2f, come apart %.2f\n", fallen, mean(0, fallen, 0.45), mean(1, fallen, 0.45), mean(2, fallen, 0.45));
    JAGE_CHECK(mean(0, 0.4, 0.45) > 0.9 && mean(1, 0.4, 0.45) < 0.35);
    JAGE_CHECK(mean(0, 8, 0.45) < 0.05 && mean(1, 8, 0.45) > 0.5);
    JAGE_CHECK(std::fabs(mean(2, 6 * std::pow(0.45, 0.32), 0.45) - 1) < 0.01 && mean(2, 4, 0.9) < mean(2, 4, 0.45));
}

// Bug: a band a pixel could not show went to its mean before the drops' cover was taken, so a fall seen from afar was not as dense as near.
JAGE_TEST(fall_shapes, a_fall_seen_from_afar_hides_as_much_as_near) {
    const Shapes& s = shapes();
    if (!s.available()) return;
    JAGE_CHECK(s.cover != nullptr);
    if (s.cover == nullptr) return;
    // the mean over a stretch of 12 m by 0.6 s at 40 moments
    const auto mean = [&](int layer, double fallen, double discharge, double pixel) {
        const double breaks = discharge / speed_at(6 * std::pow(discharge, 0.32));
        double sum = 0;
        constexpr int kPlaces = 6000;
        for (int i = 0; i < kPlaces; ++i) {
            const float across = 0.002f * static_cast<float>(i), age = static_cast<float>(age_at(fallen) + 0.6 * ((i * 37) % 101) / 101.0), seconds = 12.0f + 0.37f * static_cast<float>(i % 40);
            sum += static_cast<double>(s.cover(layer, across, age, static_cast<float>(speed_at(fallen)), static_cast<float>(discharge), static_cast<float>(breaks), seconds, static_cast<float>(pixel)));
        }
        return sum / kPlaces;
    };
    struct Case { int layer; double fallen, discharge; };
    // the fall in strands and in pieces, a thin one, and the loose drops before it
    for (const Case c : {Case{1, 4, 0.45}, Case{1, 12, 0.45}, Case{1, 28, 0.45}, Case{1, 28, 0.08}, Case{2, 12, 0.45}, Case{2, 28, 0.45}}) {
        const double near = mean(c.layer, c.fallen, c.discharge, 0.01), middle = mean(c.layer, c.fallen, c.discharge, 0.12), far = mean(c.layer, c.fallen, c.discharge, 0.5), farthest = mean(c.layer, c.fallen, c.discharge, 4);
        std::printf("    layer %d, %4.1f m down, %.2f m2/s: hides %.3f at a pixel of 1 cm, %.3f at 12 cm, %.3f at 50 cm, %.3f at 4 m\n", c.layer, c.fallen, c.discharge, near, middle, far, farthest);
        JAGE_CHECK(near > 0.02);
        for (const double seen : {middle, far, farthest}) JAGE_CHECK(std::fabs(seen / near - 1) < 0.08);
    }
}

// Spray by the water's energy: hand-high under two metres, a cloud of several metres under 28; a thrown handful of drops is no larger than a man.
JAGE_TEST(fall_shapes, spray_grows_with_the_water_times_its_height) {
    const Shapes& s = shapes();
    if (!s.available()) return;
    JAGE_CHECK(s.piece != nullptr);
    if (s.piece == nullptr) return;
    const auto most = [&](int kind, int what, double height) { return static_cast<double>(s.piece(kind, what, static_cast<float>(0.45 * height), static_cast<float>(speed_at(height)))); };
    for (const double h : {2.0, 8.0, 28.0}) std::printf("    %4.1f m: drops fly %.2f m high, a handful %.2f m, the cloud's largest piece %.2f m, its highest %.2f m\n", h, most(0, 0, h), most(0, 1, h), most(1, 1, h), most(1, 0, h));
    JAGE_CHECK(most(0, 0, 2) < 0.4 && most(0, 0, 28) > 1.5 && most(0, 0, 28) < 5);
    JAGE_CHECK(most(0, 1, 28) < 1.9 && most(0, 1, 2) < 0.7 && most(1, 1, 2) < 0.6 && most(1, 0, 28) > 3 && most(1, 0, 28) < 9);
}

// Bug: a piece's kind came through its triangle as 62.99999 at some pixels and was cut to another kind there, a grid of dots over the cloud.
JAGE_TEST(fall_shapes, a_piece_is_of_its_kind_at_every_pixel) {
    const Shapes& s = shapes();
    if (!s.available()) return;
    JAGE_CHECK(s.mark != nullptr);
    if (s.mark == nullptr) return;
    const std::array<float, 3> last{31, 63, 63};
    for (int kind = 0; kind < 3; ++kind)
        for (const float off : {-1e-6f, -1e-7f, 0.0f, 1e-7f, 1e-6f}) {
            JAGE_CHECK(s.mark(kind, 0, off) == static_cast<float>(kind));
            JAGE_CHECK(s.mark(kind, 1, off) == last[static_cast<std::size_t>(kind)]);
        }
}

// Bug: spray was made of slivers. A drop is round, its rim soft, none is cut at its cell's side, and from afar they are as much water as near.
JAGE_TEST(fall_shapes, a_drop_is_round_with_a_soft_rim) {
    const Shapes& s = shapes();
    if (!s.available()) return;
    JAGE_CHECK(s.drops != nullptr);
    if (s.drops == nullptr) return;
    constexpr int kSide = 768;
    constexpr double kCells = 24;
    double sum = 0, square = 0, border = 0, step = 0;
    for (int j = 0; j < kSide; ++j)
        for (int i = 0; i < kSide; ++i) {
            const float x = static_cast<float>(kCells * (i + 0.5) / kSide), y = static_cast<float>(kCells * (j + 0.5) / kSide), next = static_cast<float>(kCells * (i + 1.5) / kSide);
            const double here = static_cast<double>(s.drops(x, y, 0.8f, 0));
            sum += here;
            square += here > 0 ? 1 : 0;
            step = std::max(step, std::fabs(static_cast<double>(s.drops(next, y, 0.8f, 0)) - here));
            if (i % 32 == 0) border = std::max(border, static_cast<double>(s.drops(std::floor(x), y, 0.8f, 0)));
        }
    const double near = sum / (kSide * kSide), far = static_cast<double>(s.drops(0.5f, 0.5f, 0.8f, 2));
    std::printf("    drops hide %.4f near, %.4f from afar, cover %.3f of the place; %.4f at a cell's side, %.3f the steepest step in 1/32 of a cell\n", near, far, square / (kSide * kSide), border, step);
    JAGE_CHECK(std::fabs(near / far - 1) < 0.12);
    JAGE_CHECK(border < 1e-4);
    JAGE_CHECK(step < 0.35);
}

// Bug: the foam lay on the pool as a flat plate with hard holes and a bright rim. It thins out from the landing to nothing.
JAGE_TEST(fall_shapes, foam_thins_out_without_a_rim) {
    const Shapes& s = shapes();
    if (!s.available()) return;
    JAGE_CHECK(s.pool != nullptr);
    if (s.pool == nullptr) return;
    for (const int low : {0, 1}) {
        const auto mean = [&](int what, double away, double pixel) {
            double sum = 0;
            for (int i = 0; i < 3000; ++i) sum += static_cast<double>(s.pool(what, low, static_cast<float>(6.0 * ((i * 37) % 600) / 600.0 - 3), static_cast<float>(away), 3.0f + 0.41f * static_cast<float>(i % 50), static_cast<float>(pixel)));
            return sum / 3000;
        };
        std::array<double, 9> foam{};
        for (std::size_t i = 0; i < foam.size(); ++i) foam[i] = mean(0, 0.3 + 1.05 * static_cast<double>(i), 0.005);
        double steepest = 0;
        for (int i = 0; i < 4000; ++i) {
            const float x = 0.0015f * static_cast<float>(i) - 3, y = 1.0f + 7.0f * static_cast<float>((i * 29) % 400) / 400;
            steepest = std::max(steepest, std::fabs(static_cast<double>(s.pool(0, low, x + 0.01f, y, 5, 0.005f)) - static_cast<double>(s.pool(0, low, x, y, 5, 0.005f))));
        }
        std::printf("    %s: foam", low != 0 ? "Low" : "High");
        for (const double f : foam) std::printf(" %.2f", f);
        std::printf(" outwards, %.2f near and %.2f from afar at 4 m, bubbles %.2f at 5 m, steepest step in a centimetre %.2f\n", mean(0, 4, 0.005), mean(0, 4, 0.5), mean(1, 5, 0.005), steepest);
        JAGE_CHECK(foam[0] > 0.9 && foam[8] < 0.03);
        for (std::size_t i = 1; i < foam.size(); ++i) JAGE_CHECK(foam[i] < foam[i - 1] + 0.02);
        for (std::size_t i = 1; i < foam.size(); ++i) JAGE_CHECK(foam[i - 1] - foam[i] < 0.35);
        JAGE_CHECK(steepest < 0.5);
        JAGE_CHECK(mean(1, 5, 0.005) > 0.05);
    }
}

// Bug: the cloud at the foot was one grey. It takes the sun from itself: bright where the light comes in, dim behind, and a thin one hardly.
JAGE_TEST(fall_shapes, the_cloud_stands_in_its_own_shade) {
    const Shapes& s = shapes();
    if (!s.available()) return;
    JAGE_CHECK(s.shade != nullptr);
    if (s.shade == nullptr) return;
    const auto left = [&](double x, double y, double z, double high) { return std::exp(-static_cast<double>(s.shade(static_cast<float>(x), static_cast<float>(y), static_cast<float>(z), static_cast<float>(high)))); };
    const double sunny = left(0, 6, 7, 7), middle = left(0, 1, 1.5, 7), lee = left(0, 0.2, -2.5, 7), aside = left(9, 1, 1.5, 7), small = left(0, 0.1, -0.3, 0.6);
    std::printf("    of the sun comes through: %.2f on its side, %.2f in the middle, %.2f behind, %.2f beside, %.2f behind a small fall's\n", sunny, middle, lee, aside, small);
    JAGE_CHECK(sunny > 0.8 && lee < 0.5 && middle > lee && middle < 0.7 * sunny && aside > 0.75 && small > 0.75);
}

JAGE_TEST(fall_shapes, merged_mist_transmits_the_same_light_through_a_fade) {
    if (!shapes().available()) return;
    const auto transmission = shapes().transmission;
    JAGE_CHECK(transmission != nullptr);
    if (!transmission) return;
    for (const float a : {0.005f, 0.03f, 0.1f}) {
        const double before = std::pow(1.0 - static_cast<double>(a), 32);
        for (const float fade : {0.01f, 0.5f, 1.0f}) {
            const float weight = 32 / (4 + 4 * fade);
            const double after = static_cast<double>(transmission(a, 4, weight, 1)) * static_cast<double>(transmission(a, 4, weight, fade));
            JAGE_CHECK(std::fabs(after - before) < 1e-5);
        }
    }
}
