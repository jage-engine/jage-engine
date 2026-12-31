/* A detector written in C against jage/ar/detector.h: the bounding box of a region's dark pixels as one marker (the contract test). */
#include "jage/ar/detector.h"

#include <stddef.h>

typedef struct ContractDetector {
    uint32_t opened;
    uint32_t calls;
    uint32_t pixels;
} ContractDetector;

static ContractDetector g_state;

void* contract_detector_open(uint32_t abi, void* user) {
    (void)user;
    if (abi != JAGE_AR_DETECTOR_ABI) return NULL;
    g_state.opened += 1;
    return &g_state;
}

uint32_t contract_detector_detect(void* detector, const JageArDetectorImage* image, JageArDetectorMarker* out, uint32_t capacity) {
    ContractDetector* d = (ContractDetector*)detector;
    uint32_t x0 = image->width, y0 = image->height, x1 = 0, y1 = 0;
    d->calls += 1;
    d->pixels += image->width * image->height;
    for (uint32_t y = 0; y < image->height; ++y)
        for (uint32_t x = 0; x < image->width; ++x)
            if (image->pixels[(size_t)y * image->stride + x] < 64) {
                if (x < x0) x0 = x;
                if (y < y0) y0 = y;
                if (x > x1) x1 = x;
                if (y > y1) y1 = y;
            }
    if (capacity == 0 || x1 < x0 || y1 < y0) return 0;
    out[0].id = image->scan != 0 ? 1u : image->expected_id;
    out[0].hamming = 0;
    out[0].margin = (float)(x1 - x0);
    out[0].corners[0] = (float)x0, out[0].corners[1] = (float)y1;
    out[0].corners[2] = (float)x1, out[0].corners[3] = (float)y1;
    out[0].corners[4] = (float)x1, out[0].corners[5] = (float)y0;
    out[0].corners[6] = (float)x0, out[0].corners[7] = (float)y0;
    return 1;
}

void contract_detector_close(void* detector) { ((ContractDetector*)detector)->opened += 100; }

uint32_t contract_detector_state(uint32_t which) { return which == 0 ? g_state.opened : which == 1 ? g_state.calls : g_state.pixels; }
