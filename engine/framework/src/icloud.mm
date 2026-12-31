#import <Foundation/Foundation.h>

#include "jage/framework/storage.hpp"
#include "jage/core/sha256.hpp"

#include <mutex>

namespace jage::framework {
namespace {
using R = PlatformResult;
R failure(NSError* error) {
    if (![error.domain isEqualToString:NSCocoaErrorDomain]) return R::IoFailure;
    switch (error.code) {
    case NSFileNoSuchFileError:
    case NSFileReadNoSuchFileError: return R::NotFound;
    case NSFileWriteOutOfSpaceError:
    case NSUbiquitousFileNotUploadedDueToQuotaError: return R::NotEnoughSpace;
    case NSUserCancelledError: return R::Cancelled;
    case NSFileLockingError:
    case NSUbiquitousFileUnavailableError:
    case NSUbiquitousFileUbiquityServerNotAvailable: return R::Busy;
    default: return R::IoFailure;
    }
}

NSString* string(std::string_view text) {
    return [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSUTF8StringEncoding];
}

struct Documents {
    std::mutex mutex;
    NSURL* folder = nil;
    id token = nil;
    std::string account;
    std::string identifier;
};

std::string identity(std::shared_ptr<Documents> docs) {
    @autoreleasepool {
        id current = NSFileManager.defaultManager.ubiquityIdentityToken;
        const std::lock_guard lock(docs->mutex);
        if (!current) {
            docs->folder = nil;
            docs->token = nil;
            docs->account.clear();
            return {};
        }
        if ([current isEqual:docs->token]) return docs->account;
        docs->token = current;
        docs->folder = nil;
        docs->account.clear();
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            @autoreleasepool {
                NSFileManager* files = NSFileManager.defaultManager;
                NSURL* root = [files URLForUbiquityContainerIdentifier:docs->identifier.empty() ? nil : string(docs->identifier)];
                NSURL* folder = [root URLByAppendingPathComponent:@"jage-storage" isDirectory:YES];
                NSData* bytes = [NSKeyedArchiver archivedDataWithRootObject:current requiringSecureCoding:NO error:nullptr];
                if (!folder || !bytes || ![files createDirectoryAtURL:folder withIntermediateDirectories:YES attributes:nil error:nullptr]) return;
                const auto digest = jage::core::sha256(std::span<const std::uint8_t>(static_cast<const std::uint8_t*>(bytes.bytes), static_cast<std::size_t>(bytes.length)));
                const std::lock_guard update(docs->mutex);
                if (![current isEqual:docs->token]) return;
                docs->account = "icloud:" + digest.hex().substr(0, 16);
                docs->folder = folder;
            }
        });
        return {};
    }
}

NSURL* location(const std::shared_ptr<Documents>& docs, std::string_view name = {}) {
    const std::lock_guard lock(docs->mutex);
    if (![docs->token isEqual:NSFileManager.defaultManager.ubiquityIdentityToken]) return nil;
    if (name.empty()) return docs->folder;
    if (!name.ends_with(".jage") || !storage_name(name.substr(0, name.size() - 5))) return nil;
    return [docs->folder URLByAppendingPathComponent:string(name) isDirectory:NO];
}

R read_document(NSURL* url, bool remote, Bytes& out) {
    if (!url) return R::SignedOut;
    auto* coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSError* error = nil;
    __block R result = R::IoFailure;
    [coordinator coordinateReadingItemAtURL:url options:0 error:&error byAccessor:^(NSURL* path) {
        NSURL* target = path;
        if (remote) {
            NSFileVersion* newest = nil;
            for (NSFileVersion* version in [NSFileVersion unresolvedConflictVersionsOfItemAtURL:path])
                if (!newest || [version.modificationDate compare:newest.modificationDate] == NSOrderedDescending) newest = version;
            if (!newest) { result = R::NotFound; return; }
            target = newest.URL;
        }
        NSError* cause = nil;
        NSString* status = nil;
        [target getResourceValue:&status forKey:NSURLUbiquitousItemDownloadingStatusKey error:nullptr];
        if ([status isEqualToString:NSURLUbiquitousItemDownloadingStatusNotDownloaded]) {
            result = [NSFileManager.defaultManager startDownloadingUbiquitousItemAtURL:target error:&cause] ? R::Busy : failure(cause);
            return;
        }
        NSData* data = [NSData dataWithContentsOfURL:target options:NSDataReadingMappedIfSafe error:&cause];
        if (!data) { result = failure(cause); return; }
        if (data.length == 0 || data.length > (512u << 20)) { result = R::Corrupt; return; }
        const auto* start = static_cast<const std::uint8_t*>(data.bytes);
        out.assign(start, start + data.length);
        result = R::Ok;
    }];
    return error ? failure(error) : result;
}

R change_document(NSURL* url, const Bytes* bytes, bool resolve) {
    if (!url) return R::SignedOut;
    auto* coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    NSError* error = nil;
    __block R result = R::IoFailure;
    const auto options = bytes ? NSFileCoordinatorWritingForReplacing : NSFileCoordinatorWritingForDeleting;
    [coordinator coordinateWritingItemAtURL:url options:options error:&error byAccessor:^(NSURL* path) {
        NSArray<NSFileVersion*>* conflicts = [NSFileVersion unresolvedConflictVersionsOfItemAtURL:path];
        if (conflicts.count && !resolve) { result = R::Conflict; return; }
        if (!conflicts.count && resolve) { result = R::NotFound; return; }
        NSError* cause = nil;
        if (bytes) {
            NSData* data = [NSData dataWithBytes:bytes->data() length:bytes->size()];
            if (![data writeToURL:path options:NSDataWritingAtomic error:&cause]) { result = failure(cause); return; }
            for (NSFileVersion* version in conflicts) version.resolved = YES;
            if (resolve) [NSFileVersion removeOtherVersionsOfItemAtURL:path error:nullptr];
        } else if (![NSFileManager.defaultManager removeItemAtURL:path error:&cause]) { result = failure(cause); return; }
        result = R::Ok;
    }];
    return error ? failure(error) : result;
}
}  // namespace

CloudGateway icloud_documents(std::string identifier) {
    auto docs = std::make_shared<Documents>();
    docs->identifier = std::move(identifier);
    CloudGateway cloud;
    cloud.account = [docs] { return identity(docs); };
    cloud.state = [docs](auto name) {
        @autoreleasepool {
            NSURL* url = location(docs, name);
            if (!url) return SyncState::Offline;
            if ([NSFileVersion unresolvedConflictVersionsOfItemAtURL:url].count) return SyncState::Conflict;
            NSNumber* uploading = nil;
            NSNumber* downloading = nil;
            [url getResourceValue:&uploading forKey:NSURLUbiquitousItemIsUploadingKey error:nullptr];
            [url getResourceValue:&downloading forKey:NSURLUbiquitousItemIsDownloadingKey error:nullptr];
            return uploading.boolValue || downloading.boolValue ? SyncState::Syncing : SyncState::Synced;
        }
    };
    cloud.list = [docs](auto& paths) {
        @autoreleasepool {
            NSURL* folder = location(docs);
            if (!folder) return R::SignedOut;
            NSError* error = nil;
            NSArray<NSURL*>* files = [NSFileManager.defaultManager contentsOfDirectoryAtURL:folder includingPropertiesForKeys:nil options:0 error:&error];
            if (!files) return failure(error);
            for (NSURL* file in files) paths.emplace_back(file.lastPathComponent.UTF8String);
            return R::Ok;
        }
    };
    cloud.read = [docs](auto name, bool remote, Bytes& out) {
        @autoreleasepool { return read_document(location(docs, name), remote, out); }
    };
    cloud.replace = [docs](auto name, const Bytes& data, const StorageMetadata&, bool resolve) {
        @autoreleasepool { return change_document(location(docs, name), &data, resolve); }
    };
    cloud.remove = [docs](auto name) {
        @autoreleasepool { return change_document(location(docs, name), nullptr, false); }
    };
    cloud.space = [docs] {
        @autoreleasepool {
            NSNumber* free = nil;
            [location(docs) getResourceValue:&free forKey:NSURLVolumeAvailableCapacityForImportantUsageKey error:nullptr];
            return StorageSpace{free ? free.longLongValue : -1, -1, 0};
        }
    };
    cloud.background_commits = true;
    return cloud;
}
}  // namespace jage::framework
