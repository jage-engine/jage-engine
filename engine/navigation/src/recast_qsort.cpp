// The stable sort behind Recast's and Detour's qsort calls: equal keys keep their order on every C library (manual 47).
#include <cstddef>
#include <cstdlib>
#include <cstring>

void jage_recast_qsort(void* base, size_t count, size_t size, int (*compare)(const void*, const void*));

namespace {

void insertion(unsigned char* a, std::size_t count, std::size_t size, int (*compare)(const void*, const void*), unsigned char* tmp) {
    for (std::size_t i = 1; i < count; ++i) {
        std::memcpy(tmp, a + i * size, size);
        std::size_t j = i;
        while (j > 0 && compare(a + (j - 1) * size, tmp) > 0) {
            std::memcpy(a + j * size, a + (j - 1) * size, size);
            --j;
        }
        std::memcpy(a + j * size, tmp, size);
    }
}

}  // namespace

void jage_recast_qsort(void* base, size_t count, size_t size, int (*compare)(const void*, const void*)) {
    if (count < 2 || size == 0) return;
    unsigned char* a = static_cast<unsigned char*>(base);
    unsigned char* buf = static_cast<unsigned char*>(std::malloc(count * size + size));
    if (buf == nullptr) {
        unsigned char one[256];
        unsigned char* tmp = size <= sizeof one ? one : static_cast<unsigned char*>(std::malloc(size));
        if (tmp == nullptr) return;
        insertion(a, count, size, compare, tmp);
        if (tmp != one) std::free(tmp);
        return;
    }
    unsigned char* tmp = buf + count * size;
    constexpr std::size_t kRun = 16;
    for (std::size_t s = 0; s < count; s += kRun) insertion(a + s * size, count - s < kRun ? count - s : kRun, size, compare, tmp);
    unsigned char* src = a;
    unsigned char* dst = buf;
    for (std::size_t width = kRun; width < count; width *= 2) {
        for (std::size_t lo = 0; lo < count; lo += 2 * width) {
            const std::size_t mid = lo + width < count ? lo + width : count;
            const std::size_t hi = lo + 2 * width < count ? lo + 2 * width : count;
            std::size_t i = lo, j = mid, k = lo;
            while (i < mid && j < hi) {
                if (compare(src + j * size, src + i * size) < 0) { std::memcpy(dst + k * size, src + j * size, size); ++j; }
                else { std::memcpy(dst + k * size, src + i * size, size); ++i; }
                ++k;
            }
            if (i < mid) std::memcpy(dst + k * size, src + i * size, (mid - i) * size);
            else if (j < hi) std::memcpy(dst + k * size, src + j * size, (hi - j) * size);
        }
        unsigned char* t = src; src = dst; dst = t;
    }
    if (src != a) std::memcpy(a, src, count * size);
    std::free(buf);
}
