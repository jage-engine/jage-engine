// The built player on iOS (manual 26, "The host"): main hands the process to UIKit, the engine thread enters jage_ios_main.
#include "jage/platform/ios.hpp"
#include "jage/player/player.hpp"
#if JAGE_PLAYER_LIFECYCLE_DRILL
#import <UIKit/UIKit.h>

#include <cstdint>
#include <cstdlib>

#include "jage/core/diagnostics.hpp"
#endif

extern "C" __attribute__((visibility("default"))) int jage_ios_main(int argc, char** argv);

extern "C" int jage_ios_main(int argc, char** argv) { return jage::player::main_entry(argc, argv); }

#if JAGE_PLAYER_LIFECYCLE_DRILL
namespace {

// JAGE_LIFECYCLE_DRILL=<after s>,<away s>[,memory][,end]: when the scene first becomes active, how long until it leaves, how long it stays
// away, a memory warning while away, and the end (applicationWillTerminate:) in the background instead of the return.
struct Drill {
    double after = 6.0, away = 3.0;
    bool memory = false, end = false;
};

Drill read_drill() {
    Drill d;
    const char* text = std::getenv("JAGE_LIFECYCLE_DRILL");
    if (text == nullptr) return d;
    NSArray<NSString*>* parts = [[NSString stringWithUTF8String:text] componentsSeparatedByString:@","];
    if (parts.count > 0) d.after = parts[0].doubleValue;
    if (parts.count > 1) d.away = parts[1].doubleValue;
    for (NSString* p in parts) {
        if ([p isEqualToString:@"memory"]) d.memory = true;
        if ([p isEqualToString:@"end"]) d.end = true;
    }
    return d;
}

dispatch_time_t after(double seconds) { return dispatch_time(DISPATCH_TIME_NOW, static_cast<std::int64_t>(seconds * 1e9)); }

void say(const char* what) { jage::core::emit(jage::core::Severity::Info, "drill", what); }

// The scene and application delegates get the calls UIKit makes when the user leaves the app and comes back, on the main thread.
void install_drill() {
    const Drill d = read_drill();
    __block bool armed = true;
    [NSNotificationCenter.defaultCenter addObserverForName:UISceneDidActivateNotification object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification* note) {
        if (!armed) return;
        armed = false;
        UIScene* scene = note.object;
        dispatch_after(after(d.after), dispatch_get_main_queue(), ^{
            id<UISceneDelegate> s = scene.delegate;
            say("the scene resigns and enters the background");
            [s sceneWillResignActive:scene];
            [s sceneDidEnterBackground:scene];
            if (d.memory) {
                dispatch_after(after(d.away / 2), dispatch_get_main_queue(), ^{
                    say("a memory warning in the background");
                    [UIApplication.sharedApplication.delegate applicationDidReceiveMemoryWarning:UIApplication.sharedApplication];
                });
            }
            dispatch_after(after(d.away), dispatch_get_main_queue(), ^{
                if (d.end) {
                    say("the app ends in the background");
                    [UIApplication.sharedApplication.delegate applicationWillTerminate:UIApplication.sharedApplication];
                    return;
                }
                say("the scene enters the foreground and becomes active");
                [s sceneWillEnterForeground:scene];
                [s sceneDidBecomeActive:scene];
            });
        });
    }];
}

}  // namespace
#endif

int main(int argc, char** argv) {
#if JAGE_PLAYER_LIFECYCLE_DRILL
    install_drill();
#endif
    return jage::platform::ios::run_application(argc, argv);
}
