// macOS backend of desktop.hpp: Finder's selection and the programs for text; the windows' part is in window_macos.mm.
#import <Cocoa/Cocoa.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>

#include <string>

#include "jage/platform/desktop.hpp"
#include "jage/platform/process.hpp"

namespace jage::platform {
namespace backend {

bool native_trash(std::string_view path, std::string* trashed, std::string& error) {
    @autoreleasepool {
        NSURL* url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:std::string(path).c_str()]];
        NSURL* to = nil;
        NSError* why = nil;
        if (![[NSFileManager defaultManager] trashItemAtURL:url resultingItemURL:&to error:&why]) {
            error = why != nil ? std::string(why.localizedDescription.UTF8String) : "the trash refused " + std::string(path);
            return false;
        }
        if (trashed != nullptr && to != nil) *trashed = to.path.UTF8String;
        return true;
    }
}

bool native_reveal(std::string_view path, std::string&) {
    @autoreleasepool {
        [[NSWorkspace sharedWorkspace] activateFileViewerSelectingURLs:@[[NSURL fileURLWithPath:[NSString stringWithUTF8String:std::string(path).c_str()]]]];
        return true;
    }
}

bool native_open_text(std::string_view path, bool text_editor, std::string& program) {
    @autoreleasepool {
        NSWorkspace* system = [NSWorkspace sharedWorkspace];
        NSURL* file = [NSURL fileURLWithPath:[NSString stringWithUTF8String:std::string(path).c_str()]];
        NSURL* app = text_editor ? [system URLForApplicationToOpenContentType:UTTypePlainText] : [system URLForApplicationToOpenURL:file];
        if (app == nil && !text_editor) return false;
        if (app != nil) {
            program = [[NSFileManager defaultManager] displayNameAtPath:app.path].UTF8String;
            if (program.ends_with(".app")) program.resize(program.size() - 4);
        }
        if (!text_editor) return open_in_default_app(path);
        ProcessResult r;
        const std::string_view args[] = {"-t", path};
        return run_process(ProgramClass::UserSetting, "open", args, r) && r.exit_code == 0;
    }
}

}  // namespace backend
std::string_view file_manager_name() noexcept { return "Finder"; }
}  // namespace jage::platform
