// Test library B of the library test: the layout of A with other strings, so a copy of B loaded over the addresses A left holds other data there.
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

const Name kNames[] = {Name("A"),     Name("BB"),       Name("CCC"),       Name("DDDD"),       Name("EEEEE"),  Name("FFFFFF"),
                       Name("GGGGGGG"), Name("HHHHHHHH"), Name("IIIIIIIII"), Name("JJJJJJJJJJ"), Name("TgTrail")};

char g_scratch[100];

}  // namespace

extern "C" JAGE_TESTLIB_EXPORT int jage_platform_testlib_value() {
    g_scratch[3] = 1;
    int sum = 0;
    for (const Name& n : kNames) sum += static_cast<int>(n.text.size()) + (n.text[0] == '\0' ? 1000 : 0);
    return sum + g_scratch[3] - 1;
}
