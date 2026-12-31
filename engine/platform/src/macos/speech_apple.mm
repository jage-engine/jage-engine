// Text-to-speech on macOS and iOS through AVFoundation's AVSpeechSynthesizer (manual 04, "Text to speech"); no AppKit, one file for both.
#import <AVFoundation/AVFoundation.h>
#import <Foundation/Foundation.h>
#include <TargetConditionals.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <unordered_set>

#include "jage/core/diagnostics.hpp"
#include "jage/core/profiler.hpp"

#include "../common/speech_internal.hpp"

namespace sp = jage::platform::speech;

// Maps the one utterance in flight to its id; the delegate's calls may come from any thread.
@interface JageSpeechDelegate : NSObject <AVSpeechSynthesizerDelegate>
- (void)track:(AVSpeechUtterance*)utterance id:(sp::UtteranceId)id;
@end

@implementation JageSpeechDelegate {
    std::mutex _mutex;
    AVSpeechUtterance* _current;
    sp::UtteranceId _id;
}
- (void)track:(AVSpeechUtterance*)utterance id:(sp::UtteranceId)id {
    const std::lock_guard lock(_mutex);
    _current = utterance;
    _id = id;
}
- (sp::UtteranceId)idOf:(AVSpeechUtterance*)utterance {
    const std::lock_guard lock(_mutex);
    return utterance == _current ? _id : 0;
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didStartSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer;
    if (const sp::UtteranceId id = [self idOf:utterance]; id != 0) sp::report_started(id);
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer willSpeakRangeOfSpeechString:(NSRange)range utterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer;
    if (const sp::UtteranceId id = [self idOf:utterance]; id != 0)
        sp::report_word16(id, static_cast<std::uint32_t>(range.location), static_cast<std::uint32_t>(range.length));
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didFinishSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer;
    if (const sp::UtteranceId id = [self idOf:utterance]; id != 0) sp::report_finished(id);
}
- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didCancelSpeechUtterance:(AVSpeechUtterance*)utterance {
    (void)synthesizer;
    if (const sp::UtteranceId id = [self idOf:utterance]; id != 0) sp::report_stopped(id);
}
@end

namespace jage::platform::speech::detail {
namespace {

VoiceQuality quality_of(AVSpeechSynthesisVoice* v) {
    if (@available(macOS 13.0, iOS 16.0, *)) {
        if (v.quality == AVSpeechSynthesisVoiceQualityPremium) return VoiceQuality::Premium;
    }
    if (v.quality == AVSpeechSynthesisVoiceQualityEnhanced) return VoiceQuality::Enhanced;
    if (v.quality == AVSpeechSynthesisVoiceQualityDefault) return VoiceQuality::Default;
    return VoiceQuality::Unknown;
}

std::string utf8(NSString* s) { return s != nil ? std::string(s.UTF8String != nullptr ? s.UTF8String : "") : std::string(); }

// Never-destroyed table of warm-up tokens: blocks capture only plain integers (manual 04, "Objective-C blocks").
class WarmTokens {
public:
    std::uint64_t add() {
        const std::lock_guard<std::mutex> lock(m_);
        const std::uint64_t id = ++next_;
        pending_.clear();  // only the newest warm-up reports its end, as the worker expects
        pending_.insert(id);
        return id;
    }
    bool finish(std::uint64_t id) {
        const std::lock_guard<std::mutex> lock(m_);
        return pending_.erase(id) != 0;
    }
private:
    std::mutex m_;
    std::uint64_t next_ = 0;
    std::unordered_set<std::uint64_t> pending_;
};

WarmTokens& warm_tokens() {
    static auto* tokens = new WarmTokens();
    return *tokens;
}

LoopWatch& loop_watch() {
    static auto* watch = new LoopWatch();
    return *watch;
}

// Every 5 s while the frame that spoke still runs; a standing loop is named once per process.
void watch_main_loop(std::uint64_t utterance, double seconds) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<std::int64_t>(5 * NSEC_PER_SEC)), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        static std::atomic<bool> named{false};
        const LoopWatch::State state = loop_watch().check(utterance, core::current_frame(), seconds + 5.0);
        if (state == LoopWatch::State::Busy) watch_main_loop(utterance, seconds + 5.0);
        if (state == LoopWatch::State::Stands && !named.exchange(true))
            core::emit(core::Severity::Warning, "platform", "speech events wait for the main run loop: call platform::poll_events or speech::wait(0) on the main thread");
    });
}

class AppleBackend final : public SystemBackend {
public:
    std::string_view name() const noexcept override { return "avfoundation"; }

    void open() override {
        @autoreleasepool {
            synthesizer_ = [[AVSpeechSynthesizer alloc] init];
            delegate_ = [[JageSpeechDelegate alloc] init];
            synthesizer_.delegate = delegate_;
#if TARGET_OS_IPHONE
            if (@available(iOS 13.0, *)) synthesizer_.usesApplicationAudioSession = YES;
#endif
            std::vector<Voice> list;
            for (AVSpeechSynthesisVoice* v in [AVSpeechSynthesisVoice speechVoices]) {
                Voice out;
                out.id = utf8(v.identifier);
                out.name = utf8(v.name);
                out.language = utf8(v.language);
                out.quality = quality_of(v);
                list.push_back(std::move(out));
            }
            Capabilities caps;
            caps.word_events = true;
            caps.pause = PauseKind::InPlace;
            report_ready(caps, std::move(list));
        }
    }

    // Synthesises one word of the voice into discarded buffers: the voice loads without a sound or the audio session.
    void warm(const std::string& voice) override {
        @autoreleasepool {
            AVSpeechUtterance* u = [AVSpeechUtterance speechUtteranceWithString:@"a"];
            if (!voice.empty()) {
                NSString* id = [NSString stringWithUTF8String:voice.c_str()];
                AVSpeechSynthesisVoice* v = id != nil ? [AVSpeechSynthesisVoice voiceWithIdentifier:id] : nil;
                if (v != nil) u.voice = v;
            }
            const std::uint64_t token = warm_tokens().add();
            const std::uint64_t generation = open_generation();
            [synthesizer_ writeUtterance:u toBufferCallback:^(AVAudioBuffer* buffer) {
                (void)buffer;
                if (warm_tokens().finish(token)) report_warmed(generation);
            }];
            // a buffer callback that never comes ends the warm-up after 10 s
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, static_cast<std::int64_t>(10 * NSEC_PER_SEC)), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                if (warm_tokens().finish(token)) report_warmed(generation);
            });
        }
    }

    void start(const Request& r) override {
        @autoreleasepool {
            NSString* text = [[NSString alloc] initWithBytes:r.text.data() length:r.text.size() encoding:NSUTF8StringEncoding];
            AVSpeechUtterance* u = [AVSpeechUtterance speechUtteranceWithString:text != nil ? text : @""];
            if (!r.voice.empty()) {
                NSString* id = [NSString stringWithUTF8String:r.voice.c_str()];
                AVSpeechSynthesisVoice* voice = id != nil ? [AVSpeechSynthesisVoice voiceWithIdentifier:id] : nil;
                if (voice == nil) {
                    report_failed(r.id, Failure::UnknownVoice, "AVFoundation has no voice " + r.voice);
                    return;
                }
                u.voice = voice;
            }
            u.rate = std::clamp(AVSpeechUtteranceDefaultSpeechRate * r.rate, AVSpeechUtteranceMinimumSpeechRate, AVSpeechUtteranceMaximumSpeechRate);
            u.pitchMultiplier = r.pitch;
            u.volume = r.volume;
            [delegate_ track:u id:r.id];
            [synthesizer_ speakUtterance:u];
            // the delegate's calls come on the main thread, as this block does
            const std::uint64_t utterance = loop_watch().begin(core::current_frame());
            dispatch_async(dispatch_get_main_queue(), ^{ loop_watch().turned(utterance); });
            watch_main_loop(utterance, 0.0);
        }
    }

    void stop() override {
        @autoreleasepool {
            [delegate_ track:nil id:0];
            [synthesizer_ stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
            loop_watch().end();
        }
    }
    bool pause() override {
        @autoreleasepool {
            return [synthesizer_ pauseSpeakingAtBoundary:AVSpeechBoundaryImmediate];
        }
    }
    bool resume() override {
        @autoreleasepool {
            return [synthesizer_ continueSpeaking];
        }
    }

    void close() override {
        @autoreleasepool {
            if (synthesizer_ == nil) return;
            loop_watch().end();
            [delegate_ track:nil id:0];
            [synthesizer_ stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];
            synthesizer_.delegate = nil;
            synthesizer_ = nil;
            delegate_ = nil;
        }
    }

private:
    AVSpeechSynthesizer* synthesizer_ = nil;
    JageSpeechDelegate* delegate_ = nil;
};

}  // namespace

std::unique_ptr<SystemBackend> make_builtin_backend() { return std::make_unique<AppleBackend>(); }
std::string_view builtin_backend_name() noexcept { return "avfoundation"; }
std::string_view builtin_missing_reason() noexcept { return ""; }

bool main_thread_slice(double seconds) {
    if (![NSThread isMainThread]) return false;
    // a run loop without sources returns at once; the caller then sleeps on the outbox instead
    return CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, true) != kCFRunLoopRunFinished;
}

}  // namespace jage::platform::speech::detail
