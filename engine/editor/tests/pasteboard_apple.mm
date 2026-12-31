#import <AppKit/AppKit.h>

#include "pasteboard_apple.hpp"

namespace jage::editor::tests {
struct KeptPasteboard::Items { NSMutableArray<NSPasteboardItem*>* items; };

KeptPasteboard::KeptPasteboard() : items_(std::make_unique<Items>()) {
    items_->items = [NSMutableArray array];
    for (NSPasteboardItem* item in NSPasteboard.generalPasteboard.pasteboardItems) {
        NSPasteboardItem* copy = [[NSPasteboardItem alloc] init];
        for (NSPasteboardType type in item.types) if (NSData* data = [item dataForType:type]; data != nil) [copy setData:data forType:type];
        [items_->items addObject:copy];
    }
}

KeptPasteboard::~KeptPasteboard() {
    [NSPasteboard.generalPasteboard clearContents];
    if (items_->items.count > 0) [NSPasteboard.generalPasteboard writeObjects:items_->items];
}

std::vector<std::uint8_t> pasted_png() {
    NSData* data = [NSPasteboard.generalPasteboard dataForType:NSPasteboardTypePNG];
    const auto* bytes = static_cast<const std::uint8_t*>(data.bytes);
    return data == nil ? std::vector<std::uint8_t>{} : std::vector<std::uint8_t>(bytes, bytes + data.length);
}

bool pasted_image_size(double& width, double& height) {
    NSArray* images = [NSPasteboard.generalPasteboard readObjectsForClasses:@[ NSImage.class ] options:@{}];
    if (images.count == 0) return false;
    NSImageRep* rep = [images.firstObject representations].firstObject;
    width = static_cast<double>(rep.pixelsWide);
    height = static_cast<double>(rep.pixelsHigh);
    return true;
}

std::string front_application() {
    [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    NSString* id = NSWorkspace.sharedWorkspace.frontmostApplication.bundleIdentifier;
    return id == nil ? std::string() : std::string(id.UTF8String);
}
}  // namespace jage::editor::tests
