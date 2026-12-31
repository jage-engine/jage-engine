/* The marker detector contract (manual 40, "Marker detection"): a C interface an app's detector library exports, so its detector plugs into
   the engine's detector thread. Every call comes from that one thread; nothing here allocates on the engine's side. */
#ifndef JAGE_AR_DETECTOR_H
#define JAGE_AR_DETECTOR_H

#include <stdint.h>
#include "jage/core/fp_strict.hpp"

JAGE_FP_STRICT_BEGIN

#ifdef __cplusplus
extern "C" {
#endif

#define JAGE_AR_DETECTOR_ABI 1u

/* One region of a camera frame's luminance plane: the whole image (a scan) or a cut around a tracked marker. Pixel (x, y) is centred at (x, y). */
typedef struct JageArDetectorImage {
    const uint8_t* pixels;   /* the region's rows, row y at pixels[y * stride] */
    uint32_t width;          /* the region's size in pixels */
    uint32_t height;
    uint32_t stride;         /* bytes from one row's start to the next */
    int32_t x;               /* the region's top-left pixel in the camera image */
    int32_t y;
    uint32_t image_width;    /* the whole camera image */
    uint32_t image_height;
    float fx, fy, cx, cy;    /* the whole image's intrinsics */
    float pose[7];           /* the sensor's pose at the frame's centre of exposure: position, then rotation x, y, z, w; all 0 when unknown */
    int64_t timestamp_ns;    /* the frame's capture time */
    int64_t exposure_ns;     /* 0 when unknown */
    uint32_t scan;           /* 1: the whole image; 0: a region around a marker seen before */
    uint32_t expected_id;    /* the marker the region was cut for; 0xFFFFFFFF in a scan */
} JageArDetectorImage;

/* A marker found in a region: corners in the region's pixels, bottom-left, bottom-right, top-right, top-left of the black square seen from
   the front (AprilTag's order). */
typedef struct JageArDetectorMarker {
    uint32_t id;
    uint32_t hamming;  /* corrected bits */
    float margin;      /* the decoder's decision margin */
    float corners[8];  /* x, y of each corner */
} JageArDetectorMarker;

/* Exported by the app's library under these names, all called on the detector thread: open once (null refuses), detect per region (the count
   written, at most capacity), close once at the end. */
typedef void* (*JageArDetectorOpen)(uint32_t abi, void* user);
typedef uint32_t (*JageArDetectorDetect)(void* detector, const JageArDetectorImage* image, JageArDetectorMarker* out, uint32_t capacity);
typedef void (*JageArDetectorClose)(void* detector);
#define JAGE_AR_DETECTOR_OPEN "jage_ar_detector_open"
#define JAGE_AR_DETECTOR_DETECT "jage_ar_detector_detect"
#define JAGE_AR_DETECTOR_CLOSE "jage_ar_detector_close"

#ifdef __cplusplus
}
#endif

JAGE_FP_STRICT_END
#endif
