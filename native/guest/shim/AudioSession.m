#import <AVFAudio/AVFAudio.h>
#import <objc/runtime.h>
#include <math.h>

#include "audio_bridge.h"

extern uint64_t ipa_bridge(uint64_t op, uint64_t a0, uint64_t a1, uint64_t a2);

// AVAudioSession is process-wide. Preserve its real sharedInstance object;
// replace the methods whose playback policies belong to the host endpoint.
static NSString *category = @"AVAudioSessionCategorySoloAmbient";
static NSUInteger category_options;
static double preferred_rate, preferred_duration;
static double device_rate;
static BOOL active;

static double endpoint_rate(void) {
    return (double)ipa_bridge(IPAAudioRate, 0, 0, 0);
}

static BOOL session_error(NSError **error, NSInteger code) {
    if (error) *error = [NSError errorWithDomain:NSOSStatusErrorDomain code:code userInfo:nil];
    return NO;
}

static NSString *get_category(id self, SEL cmd) {
    @synchronized(self) { return category; }
}

static NSUInteger get_category_options(id self, SEL cmd) {
    @synchronized(self) { return category_options; }
}

static BOOL set_category_mode(id self, SEL cmd, NSString *value, NSString *mode, NSUInteger options, NSError **error) {
    if (![value isEqualToString:AVAudioSessionCategoryAmbient] &&
        ![value isEqualToString:AVAudioSessionCategorySoloAmbient] &&
        ![value isEqualToString:AVAudioSessionCategoryPlayback])
        return session_error(error, AVAudioSessionErrorCodeIncompatibleCategory);
    if (![mode isEqualToString:AVAudioSessionModeDefault] ||
        (options & ~AVAudioSessionCategoryOptionMixWithOthers))
        return session_error(error, AVAudioSessionErrorCodeBadParam);
    @synchronized(self) {
        category = [value copy];
        category_options = options;
    }
    return YES;
}

static BOOL set_category_options(id self, SEL cmd, NSString *value, NSUInteger options, NSError **error) {
    return set_category_mode(self, cmd, value, AVAudioSessionModeDefault, options, error);
}

static BOOL set_category(id self, SEL cmd, NSString *value, NSError **error) {
    return set_category_options(self, cmd, value, 0, error);
}

static BOOL set_active_options(id self, SEL cmd, BOOL enabled, NSUInteger options, NSError **error) {
    if (options & ~AVAudioSessionSetActiveOptionNotifyOthersOnDeactivation)
        return session_error(error, AVAudioSessionErrorCodeBadParam);
    @synchronized(self) {
        if (enabled) {
            double rate = endpoint_rate();
            if (rate <= 0) return session_error(error, AVAudioSessionErrorCodeResourceNotAvailable);
            device_rate = rate;
        }
        active = enabled;
    }
    return YES;
}

static BOOL set_active(id self, SEL cmd, BOOL enabled, NSError **error) {
    return set_active_options(self, cmd, enabled, 0, error);
}

static double get_rate(id self, SEL cmd) {
    @synchronized(self) {
        if (!active || !device_rate) device_rate = endpoint_rate();
        return device_rate;
    }
}

static BOOL set_preferred_rate(id self, SEL cmd, double rate, NSError **error) {
    if (!isfinite(rate) || rate < 8000 || rate > 192000)
        return session_error(error, AVAudioSessionErrorCodeBadParam);
    @synchronized(self) { preferred_rate = rate; }
    return YES;
}

static double get_preferred_rate(id self, SEL cmd) {
    @synchronized(self) { return preferred_rate; }
}

static BOOL set_preferred_duration(id self, SEL cmd, double duration, NSError **error) {
    if (!isfinite(duration) || duration <= 0)
        return session_error(error, AVAudioSessionErrorCodeBadParam);
    @synchronized(self) { preferred_duration = duration; }
    return YES;
}

static double get_preferred_duration(id self, SEL cmd) {
    @synchronized(self) { return preferred_duration; }
}

static double get_duration(id self, SEL cmd) {
    double rate = get_rate(self, cmd);
    return rate > 0 ? (double)IPA_AUDIO_PREFERRED_FRAMES / rate : 0;
}

void ipa_install_audio_session(void) {
    Class session = objc_lookUpClass("AVAudioSession");
    if (!session) return;
    static const struct { const char *name; IMP replacement; } overrides[] = {
        {"category", (IMP)get_category},
        {"categoryOptions", (IMP)get_category_options},
        {"setCategory:error:", (IMP)set_category},
        {"setCategory:withOptions:error:", (IMP)set_category_options},
        {"setCategory:mode:options:error:", (IMP)set_category_mode},
        {"setActive:error:", (IMP)set_active},
        {"setActive:withOptions:error:", (IMP)set_active_options},
        {"sampleRate", (IMP)get_rate},
        {"setPreferredSampleRate:error:", (IMP)set_preferred_rate},
        {"preferredSampleRate", (IMP)get_preferred_rate},
        {"setPreferredIOBufferDuration:error:", (IMP)set_preferred_duration},
        {"preferredIOBufferDuration", (IMP)get_preferred_duration},
        {"IOBufferDuration", (IMP)get_duration},
    };
    for (unsigned i = 0; i < sizeof(overrides) / sizeof(overrides[0]); ++i) {
        Method method = class_getInstanceMethod(session, sel_registerName(overrides[i].name));
        if (method) method_setImplementation(method, overrides[i].replacement);
    }
}
