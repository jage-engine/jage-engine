// The gallery and the share sheet on iOS through Photos and UIActivityViewController (manual 04, "Gallery and share sheet").
#import <Foundation/Foundation.h>
#import <Photos/Photos.h>
#import <UIKit/UIKit.h>

#include <string>

#include "../common/share_internal.hpp"
#include "ios_internal.hpp"

// The text with the subject a mail target takes.
@interface JageShareText : NSObject <UIActivityItemSource>
- (instancetype)initWithText:(NSString*)text subject:(NSString*)subject;
@end

@implementation JageShareText {
    NSString* _text;
    NSString* _subject;
}
- (instancetype)initWithText:(NSString*)text subject:(NSString*)subject {
    if ((self = [super init])) {
        _text = text;
        _subject = subject;
    }
    return self;
}
- (id)activityViewControllerPlaceholderItem:(UIActivityViewController*)controller {
    (void)controller;
    return _text;
}
- (id)activityViewController:(UIActivityViewController*)controller itemForActivityType:(UIActivityType)type {
    (void)controller;
    (void)type;
    return _text;
}
- (NSString*)activityViewController:(UIActivityViewController*)controller subjectForActivityType:(UIActivityType)type {
    (void)controller;
    (void)type;
    return _subject;
}
@end

namespace jage::platform::share::detail {
namespace {

NSString* ns(const std::string& s) {
    NSString* text = [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding];
    return text != nil ? text : @"";
}
std::string utf8(NSString* s) { return s != nil && s.UTF8String != nullptr ? std::string(s.UTF8String) : std::string(); }

// The user album of that title, the first one when several carry it; nil when none.
PHAssetCollection* album_named(NSString* title) {
    PHFetchOptions* options = [PHFetchOptions new];
    options.predicate = [NSPredicate predicateWithFormat:@"localizedTitle == %@", title];
    return [PHAssetCollection fetchAssetCollectionsWithType:PHAssetCollectionTypeAlbum subtype:PHAssetCollectionSubtypeAlbumRegular options:options].firstObject;
}

// Adds the item with add-only access; with an album title (read-write granted) into that album, made when existing is nil.
void add(const SaveRequest& r, PHAssetCollection* existing, std::string skipped) {
    const RequestId id = r.id;
    NSURL* url = [NSURL fileURLWithPath:ns(r.path)];
    NSString* file_name = ns(r.name);
    NSString* title = skipped.empty() && !r.album.empty() ? ns(r.album) : nil;
    const bool video = r.media == Media::Video;
    const std::string why = std::move(skipped);
    [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelAddOnly handler:^(PHAuthorizationStatus status) {
        if (status != PHAuthorizationStatusAuthorized && status != PHAuthorizationStatusLimited) {
            report(id, Outcome::Denied, status == PHAuthorizationStatusRestricted ? "the photo library is restricted on this device" : "the user refused adding to the photo library");
            return;
        }
        __block NSString* local = nil;
        [[PHPhotoLibrary sharedPhotoLibrary] performChanges:^{
            PHAssetCreationRequest* request = [PHAssetCreationRequest creationRequestForAsset];
            PHAssetResourceCreationOptions* options = [PHAssetResourceCreationOptions new];
            options.originalFilename = file_name;
            [request addResourceWithType:video ? PHAssetResourceTypeVideo : PHAssetResourceTypePhoto fileURL:url options:options];
            PHObjectPlaceholder* placeholder = request.placeholderForCreatedAsset;
            local = placeholder.localIdentifier;
            if (title == nil) return;
            PHAssetCollectionChangeRequest* album = existing != nil ? [PHAssetCollectionChangeRequest changeRequestForAssetCollection:existing]
                                                                    : [PHAssetCollectionChangeRequest creationRequestForAssetCollectionWithTitle:title];
            [album addAssets:@[placeholder]];
        } completionHandler:^(BOOL success, NSError* error) {
            if (success) report(id, Outcome::Saved, utf8(local), why);
            else report(id, Outcome::Failed, error != nil ? utf8(error.localizedDescription) : std::string("the photo library refused the item"));
        }];
    }];
}

class IosBackend final : public SystemBackend {
public:
    std::string_view name() const noexcept override { return "ios"; }

    void capabilities(bool& gallery, bool& sheet, std::string& reason) override {
        sheet = true;
        gallery = [NSBundle.mainBundle objectForInfoDictionaryKey:@"NSPhotoLibraryAddUsageDescription"] != nil;
        if (!gallery) reason = "player.usage.photo_library is not set: iOS ends an app that asks for the photo library without its usage text";
    }

    bool albums(std::string& reason) override {
        if ([NSBundle.mainBundle objectForInfoDictionaryKey:@"NSPhotoLibraryUsageDescription"] != nil) return true;
        reason = "player.usage.photo_album is not set: an album needs read-write photo access, and iOS ends an app that asks for it without its usage text";
        return false;
    }

    void save(const SaveRequest& r) override {
        const SaveRequest copy = r;
        // the permission alert follows the scene: the scene first turns to the game's orientation
        dispatch_async(dispatch_get_main_queue(), ^{
            ios::request_game_orientation("before the photo permission");
            if (copy.album.empty()) {
                add(copy, nil, std::string());
                return;
            }
            [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelReadWrite handler:^(PHAuthorizationStatus status) {
                if (status == PHAuthorizationStatusAuthorized) add(copy, album_named(ns(copy.album)), std::string());
                else if (status == PHAuthorizationStatusLimited) add(copy, nil, "the user gave access to selected photos only, and an album needs the whole library");
                else add(copy, nil, "the user refused read-write access to the photo library, and an album needs it");
            }];
        });
    }

    void open(const SheetRequest& r) override {
        const RequestId id = r.id;
        NSMutableArray* items = [NSMutableArray array];
        if (!r.text.empty() || !r.subject.empty()) [items addObject:[[JageShareText alloc] initWithText:ns(r.text) subject:ns(r.subject)]];
        for (const std::string& p : r.paths) [items addObject:[NSURL fileURLWithPath:ns(p)]];
        dispatch_async(dispatch_get_main_queue(), ^{
            UIViewController* root = (__bridge UIViewController*)ios::root_view_controller();
            if (root == nil) {
                report(id, Outcome::Failed, "no scene to present the share sheet in");
                return;
            }
            ios::request_game_orientation("before the share sheet");
            while (root.presentedViewController != nil) root = root.presentedViewController;
            UIActivityViewController* sheet = [[UIActivityViewController alloc] initWithActivityItems:items applicationActivities:nil];
            sheet.completionWithItemsHandler = ^(UIActivityType type, BOOL completed, NSArray* returned, NSError* error) {
                (void)returned;
                if (error != nil) report(id, Outcome::Failed, utf8(error.localizedDescription));
                else if (completed) report(id, Outcome::Shared, utf8(type));
                else report(id, Outcome::Dismissed, std::string());
            };
            // an iPad shows the sheet as a popover, anchored at the view's centre without an arrow
            if (UIPopoverPresentationController* popover = sheet.popoverPresentationController; popover != nil) {
                popover.sourceView = root.view;
                popover.sourceRect = CGRectMake(CGRectGetMidX(root.view.bounds), CGRectGetMidY(root.view.bounds), 0, 0);
                popover.permittedArrowDirections = 0;
            }
            [root presentViewController:sheet animated:YES completion:nil];
        });
    }
};

}  // namespace

std::unique_ptr<SystemBackend> make_builtin_backend() { return std::make_unique<IosBackend>(); }
std::string_view builtin_missing_reason() noexcept { return {}; }

}  // namespace jage::platform::share::detail
