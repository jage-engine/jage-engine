#import <Cocoa/Cocoa.h>
#import <CoreServices/CoreServices.h>

#include "send_quit.hpp"

int jage_test_send_quit(std::uint32_t pid, const std::string& reason, int wait_reply_s) {
    @autoreleasepool {
        NSAppleEventDescriptor* target = [NSAppleEventDescriptor descriptorWithProcessIdentifier:static_cast<pid_t>(pid)];
        NSAppleEventDescriptor* event = [NSAppleEventDescriptor appleEventWithEventClass:kCoreEventClass eventID:kAEQuitApplication targetDescriptor:target
                                                                               returnID:kAutoGenerateReturnID transactionID:kAnyTransactionID];
        if (reason.size() == 4) {
            OSType code = 0;
            for (const char c : reason) code = (code << 8) | static_cast<unsigned char>(c);
            [event setAttributeDescriptor:[NSAppleEventDescriptor descriptorWithEnumCode:code] forKeyword:kAEQuitReason];
        }
        NSError* error = nil;
        const NSAppleEventSendOptions how = wait_reply_s > 0 ? NSAppleEventSendWaitForReply : NSAppleEventSendNoReply;
        NSAppleEventDescriptor* reply = nil;
        // a process that just opened its window may not be registered for Apple events yet: procNotFound
        for (int attempt = 0; attempt < 50; ++attempt) {
            error = nil;
            reply = [event sendEventWithOptions:how | NSAppleEventSendNeverInteract timeout:wait_reply_s > 0 ? wait_reply_s : 5 error:&error];
            if (error == nil || error.code != procNotFound) break;
            [NSThread sleepForTimeInterval:0.1];
        }
        if (error != nil) return static_cast<int>(error.code) == errAETimeout ? -1 : static_cast<int>(error.code);
        NSAppleEventDescriptor* number = [reply paramDescriptorForKeyword:keyErrorNumber];
        return number != nil ? number.int32Value : 0;
    }
}

bool jage_test_hears_apple_events(std::uint32_t pid) {
    @autoreleasepool {
        NSAppleEventDescriptor* target = [NSAppleEventDescriptor descriptorWithProcessIdentifier:static_cast<pid_t>(pid)];
        NSAppleEventDescriptor* event = [NSAppleEventDescriptor appleEventWithEventClass:kCoreEventClass eventID:kAEReopenApplication targetDescriptor:target
                                                                               returnID:kAutoGenerateReturnID transactionID:kAnyTransactionID];
        const auto how = static_cast<NSAppleEventSendOptions>(NSAppleEventSendWaitForReply | NSAppleEventSendNeverInteract | kAEDoNotPromptForUserConsent);
        NSDate* until = [NSDate dateWithTimeIntervalSinceNow:10];
        while (until.timeIntervalSinceNow > 0) {
            NSError* error = nil;
            (void)[event sendEventWithOptions:how timeout:1 error:&error];
            if (error == nil) return true;
            if (error.code != procNotFound && error.code != errAETimeout) return false;
            if (error.code == procNotFound) [NSThread sleepForTimeInterval:0.1];
        }
        return false;
    }
}

void jage_test_menu_quit() {
    [NSApp performSelector:@selector(terminate:) withObject:nil afterDelay:0];
}

@protocol JageTestOpenDocsDelegate
- (void)openDocumentsEvent:(NSAppleEventDescriptor*)event withReplyEvent:(NSAppleEventDescriptor*)reply;
- (void)application:(NSApplication*)sender openURLs:(NSArray<NSURL*>*)urls;
@end

namespace {
NSAppleEventDescriptor* file_url_descriptor(const std::string& path_or_url, bool raw_url) {
    NSString* str = [[NSString alloc] initWithBytes:path_or_url.data() length:path_or_url.size() encoding:NSUTF8StringEncoding];
    if (str == nil) return nil;
    NSString* url_str = raw_url ? str : [NSURL fileURLWithPath:str].absoluteString;
    if (url_str == nil) return nil;
    NSData* data = [url_str dataUsingEncoding:NSUTF8StringEncoding];
    return [NSAppleEventDescriptor descriptorWithDescriptorType:typeFileURL data:data];
}
}  // namespace

int jage_test_send_open_documents(std::uint32_t pid, const std::vector<std::string>& paths, int wait_reply_s) {
    @autoreleasepool {
        NSAppleEventDescriptor* target = [NSAppleEventDescriptor descriptorWithProcessIdentifier:static_cast<pid_t>(pid)];
        NSAppleEventDescriptor* event = [NSAppleEventDescriptor appleEventWithEventClass:kCoreEventClass eventID:kAEOpenDocuments targetDescriptor:target
                                                                               returnID:kAutoGenerateReturnID transactionID:kAnyTransactionID];
        if (paths.size() == 1) {
            NSAppleEventDescriptor* item = file_url_descriptor(paths[0], false);
            if (item != nil) [event setParamDescriptor:item forKeyword:keyDirectObject];
        } else {
            NSAppleEventDescriptor* list = [NSAppleEventDescriptor listDescriptor];
            for (std::size_t i = 0; i < paths.size(); ++i) {
                NSAppleEventDescriptor* item = file_url_descriptor(paths[i], false);
                if (item != nil) [list insertDescriptor:item atIndex:static_cast<NSInteger>(i + 1)];
            }
            [event setParamDescriptor:list forKeyword:keyDirectObject];
        }
        NSError* error = nil;
        const NSAppleEventSendOptions how = wait_reply_s > 0 ? NSAppleEventSendWaitForReply : NSAppleEventSendNoReply;
        NSAppleEventDescriptor* reply = nil;
        for (int attempt = 0; attempt < 50; ++attempt) {
            error = nil;
            reply = [event sendEventWithOptions:how | NSAppleEventSendNeverInteract timeout:wait_reply_s > 0 ? wait_reply_s : 5 error:&error];
            if (error == nil || error.code != procNotFound) break;
            [NSThread sleepForTimeInterval:0.1];
        }
        if (error != nil) return static_cast<int>(error.code) == errAETimeout ? -1 : static_cast<int>(error.code);
        NSAppleEventDescriptor* number = [reply paramDescriptorForKeyword:keyErrorNumber];
        return number != nil ? number.int32Value : 0;
    }
}

void jage_test_deliver_open_documents_offscreen(const std::vector<std::string>& raw_urls, bool as_list, bool via_delegate) {
    @autoreleasepool {
        Class cls = NSClassFromString(@"JageAppDelegate");
        if (cls == Nil) return;
        id<JageTestOpenDocsDelegate> delegate = [[cls alloc] init];
        if (via_delegate) {
            NSMutableArray<NSURL*>* urls = [NSMutableArray array];
            for (const std::string& raw : raw_urls) {
                NSString* str = [[NSString alloc] initWithBytes:raw.data() length:raw.size() encoding:NSUTF8StringEncoding];
                NSURL* url = str != nil ? [NSURL URLWithString:str] : nil;
                if (url != nil) [urls addObject:url];
            }
            [delegate application:nil openURLs:urls];
            return;
        }
        NSAppleEventDescriptor* event = [NSAppleEventDescriptor appleEventWithEventClass:kCoreEventClass eventID:kAEOpenDocuments targetDescriptor:[NSAppleEventDescriptor nullDescriptor]
                                                                               returnID:kAutoGenerateReturnID transactionID:kAnyTransactionID];
        if (as_list) {
            NSAppleEventDescriptor* list = [NSAppleEventDescriptor listDescriptor];
            for (std::size_t i = 0; i < raw_urls.size(); ++i) {
                NSAppleEventDescriptor* item = file_url_descriptor(raw_urls[i], true);
                if (item != nil) [list insertDescriptor:item atIndex:static_cast<NSInteger>(i + 1)];
            }
            [event setParamDescriptor:list forKeyword:keyDirectObject];
        } else if (!raw_urls.empty()) {
            NSAppleEventDescriptor* item = file_url_descriptor(raw_urls[0], true);
            if (item != nil) [event setParamDescriptor:item forKeyword:keyDirectObject];
        }
        [delegate openDocumentsEvent:event withReplyEvent:nil];
    }
}
