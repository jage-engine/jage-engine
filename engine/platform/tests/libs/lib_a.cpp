// Test library A of the library test: string literals whose dynamic initialisers read them while the library loads.
#include <string_view>

#if defined(_WIN32)
#define JAGE_TESTLIB_EXPORT __declspec(dllexport)
#else
#define JAGE_TESTLIB_EXPORT __attribute__((visibility("default")))
#endif

namespace {

struct Name {
    std::string_view text;
    explicit Name(std::string_view t) : text(t) {}
};

const Name kNames[] = {Name("TgTrail"), Name("TgSpawner"), Name("TgHealth"), Name("TgBullet"), Name("TgEnemy"), Name("TgPlayer")};

}  // namespace

extern "C" JAGE_TESTLIB_EXPORT int jage_platform_testlib_value() {
    int sum = 0;
    for (const Name& n : kNames) sum += static_cast<int>(n.text.size()) + (n.text[0] == '\0' ? 1000 : 0);
    return sum;
}
