// Apple backup-exclusion attributes (NSURLIsExcludedFromBackupKey) and bundle JageStorage application on macOS and iOS.
#import <Foundation/Foundation.h>

#include "jage/core/diagnostics.hpp"
#include "jage/platform/confine.hpp"
#include "jage/platform/file.hpp"

#include <string>
#include <vector>

namespace jage::platform {
namespace {

NSString* to_nsstring(std::string_view text) {
    return [[NSString alloc] initWithBytes:text.data() length:static_cast<NSUInteger>(text.size()) encoding:NSUTF8StringEncoding];
}

NSDictionary* read_storage_dict(std::string_view plist_path, bool& readable) {
    readable = true;
    if (!plist_path.empty()) {
        NSString* ns = detail::refused_path(plist_path, detail::FileUse::Read) ? nil : to_nsstring(plist_path);
        if (!ns) { readable = false; return nil; }
        NSDictionary* info = [NSDictionary dictionaryWithContentsOfFile:ns];
        if (!info) { readable = false; return nil; }
        id entry = info[@"JageStorage"];
        return [entry isKindOfClass:[NSDictionary class]] ? static_cast<NSDictionary*>(entry) : nil;
    }
    id entry = [NSBundle.mainBundle objectForInfoDictionaryKey:@"JageStorage"];
    return [entry isKindOfClass:[NSDictionary class]] ? static_cast<NSDictionary*>(entry) : nil;
}

}  // namespace

bool set_excluded_from_backup(std::string_view path, bool excluded) {
    if (path.empty() || detail::refused_path(path, detail::FileUse::Write)) return false;
    @autoreleasepool {
        NSString* ns = to_nsstring(path);
        if (!ns) return false;
        NSURL* url = [NSURL fileURLWithPath:ns];
        if (!url) return false;
        NSError* err = nil;
        return [url setResourceValue:(excluded ? @YES : @NO) forKey:NSURLIsExcludedFromBackupKey error:&err] == YES;
    }
}

bool is_excluded_from_backup(std::string_view path) {
    if (path.empty() || detail::refused_path(path, detail::FileUse::Look)) return false;
    @autoreleasepool {
        NSString* ns = to_nsstring(path);
        if (!ns) return false;
        NSURL* url = [NSURL fileURLWithPath:ns];
        if (!url) return false;
        id value = nil;
        NSError* err = nil;
        if (![url getResourceValue:&value forKey:NSURLIsExcludedFromBackupKey error:&err]) return false;
        return [value isKindOfClass:[NSNumber class]] && static_cast<NSNumber*>(value).boolValue == YES;
    }
}

bool bundle_has_storage_attributes() noexcept {
    @autoreleasepool {
        id entry = [NSBundle.mainBundle objectForInfoDictionaryKey:@"JageStorage"];
        return [entry isKindOfClass:[NSDictionary class]] == YES;
    }
}

bool apply_bundle_storage_attributes(std::string_view data_dir, std::string_view cache_dir, std::string_view plist_path) {
    @autoreleasepool {
        bool readable = true;
        NSDictionary* storage = read_storage_dict(plist_path, readable);
        if (!readable) {
            core::emit(core::Severity::Warning, "platform", "cannot read JageStorage attributes from " + std::string(plist_path));
            return false;
        }
        if (!storage) return true;
        bool exclude_cache = true;
        if (id v = storage[@"ExcludeCacheFromBackup"]; [v isKindOfClass:[NSNumber class]]) {
            exclude_cache = static_cast<NSNumber*>(v).boolValue == YES;
        }
        bool backup_saves = true;
        if (id v = storage[@"BackupSaves"]; [v isKindOfClass:[NSNumber class]]) {
            backup_saves = static_cast<NSNumber*>(v).boolValue == YES;
        }
        std::vector<std::string> exclude_paths;
        if (id list = storage[@"ExcludeFromBackup"]; [list isKindOfClass:[NSArray class]]) {
            for (id item in static_cast<NSArray*>(list)) {
                if (![item isKindOfClass:[NSString class]]) continue;
                if (const char* utf8 = static_cast<NSString*>(item).UTF8String; utf8 != nullptr && *utf8 != '\0') {
                    exclude_paths.emplace_back(utf8);
                }
            }
        }
        return apply_storage_backup_attributes(data_dir, cache_dir, exclude_cache, backup_saves, exclude_paths);
    }
}

}  // namespace jage::platform
