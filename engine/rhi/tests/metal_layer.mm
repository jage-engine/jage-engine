// A CAMetalLayer no window shows: the surface of a swapchain in a test without a window system.
#import <QuartzCore/CAMetalLayer.h>

extern "C" {
void* jage_test_metal_layer(void);
void jage_test_release_metal_layer(void* layer);
}

void* jage_test_metal_layer(void) { return (__bridge_retained void*)[CAMetalLayer layer]; }
void jage_test_release_metal_layer(void* layer) { (void)(__bridge_transfer CAMetalLayer*)layer; }
