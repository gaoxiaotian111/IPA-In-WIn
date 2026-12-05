#import <AVFAudio/AVFAudio.h>
#include <AudioToolbox/AudioToolbox.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "audio check failed at line %d\n", __LINE__); return 1; } } while (0)

typedef struct {
    atomic_uint calls;
    atomic_uint frames_rendered;
    atomic_bool invalid;
    double sample;
    uint64_t host;
    double rate;
} RenderState;

static OSStatus render(void *context, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *time,
                       UInt32 bus, UInt32 frames, AudioBufferList *buffers) {
    RenderState *state = context;
    const AudioTimeStampFlags valid = kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid;
    if ((time->mFlags & valid) != valid || time->mHostTime < state->host ||
        time->mSampleTime != state->sample || bus != 0 || !frames || *flags ||
        buffers->mNumberBuffers != 1 || buffers->mBuffers[0].mNumberChannels != 1 ||
        buffers->mBuffers[0].mDataByteSize != frames * sizeof(int16_t)) {
        atomic_store(&state->invalid, true);
        return kAudioUnitErr_InvalidParameter;
    }
    int16_t *samples = buffers->mBuffers[0].mData;
    for (UInt32 i = 0; i < frames; ++i)
        samples[i] = (int16_t)(sin(6.283185307179586 * 440 * (state->sample + i) / state->rate) * 100);
    state->sample += frames;
    atomic_fetch_add(&state->frames_rendered, frames);
    state->host = time->mHostTime;
    atomic_fetch_add(&state->calls, 1);
    return noErr;
}

int main(void) {
    AVAudioSession *session = [AVAudioSession sharedInstance];
    NSError *error = nil;
    CHECK([session setCategory:AVAudioSessionCategoryAmbient error:&error]);
    CHECK([session.category isEqualToString:AVAudioSessionCategoryAmbient]);
    CHECK(![session setCategory:AVAudioSessionCategoryRecord error:&error]);
    CHECK(error.code == AVAudioSessionErrorCodeIncompatibleCategory);
    CHECK([session setPreferredSampleRate:24000 error:nil] && session.preferredSampleRate == 24000);
    CHECK([session setActive:YES error:nil] && session.sampleRate >= 8000 && session.IOBufferDuration > 0);
    AudioComponentDescription desc = { kAudioUnitType_Output, kAudioUnitSubType_RemoteIO,
                                       kAudioUnitManufacturer_Apple, 0, 0 };
    AudioComponent component = AudioComponentFindNext(NULL, &desc);
    AudioUnit unit = NULL;
    CHECK(component && AudioComponentInstanceNew(component, &unit) == noErr && unit);
    UInt32 size = sizeof(Float64);
    Float64 rate = 0;
    CHECK(AudioUnitGetProperty(unit, kAudioUnitProperty_SampleRate, kAudioUnitScope_Output, 0,
                               &rate, &size) == noErr && rate == session.sampleRate);
    CHECK(AudioOutputUnitStart(unit) == kAudioUnitErr_Uninitialized);
    AudioStreamBasicDescription format = {
        .mSampleRate = rate, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked,
        .mBytesPerPacket = 2, .mFramesPerPacket = 1, .mBytesPerFrame = 2,
        .mChannelsPerFrame = 1, .mBitsPerChannel = 16,
    };
    CHECK(AudioUnitSetProperty(unit, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0,
                               &format, sizeof(format)) == noErr);
    RenderState state = {.rate = rate};
    AURenderCallbackStruct callback = {.inputProc = render, .inputProcRefCon = &state};
    CHECK(AudioUnitSetProperty(unit, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0,
                               &callback, sizeof(callback)) == noErr);
    CHECK(AudioUnitInitialize(unit) == noErr);
    for (unsigned cycle = 0; cycle < 2; ++cycle) {
        CHECK(AudioOutputUnitStart(unit) == noErr);
        const struct timespec duration = {.tv_nsec = 30000000};
        for (unsigned i = 0; i < 30 && atomic_load(&state.calls) < 10; ++i)
            nanosleep(&duration, NULL);
        if (cycle == 0) {
            struct timespec begin, end;
            const struct timespec observation = {.tv_sec = 3};
            clock_gettime(CLOCK_MONOTONIC, &begin);
            unsigned before = atomic_load(&state.frames_rendered);
            nanosleep(&observation, NULL);
            unsigned rendered = atomic_load(&state.frames_rendered) - before;
            clock_gettime(CLOCK_MONOTONIC, &end);
            double seconds = end.tv_sec - begin.tv_sec + (end.tv_nsec - begin.tv_nsec) / 1e9;
            printf("audio delivery %.3f of requested rate\n", rendered / (state.rate * seconds));
        }
        CHECK(AudioOutputUnitStop(unit) == noErr);
        unsigned callbacks = atomic_exchange(&state.calls, 0);
        CHECK(callbacks >= 10 && !atomic_load(&state.invalid));
        state.sample = 0;
        printf("audio cycle %u callbacks %u at %.0f Hz\n", cycle + 1, callbacks, rate);
        nanosleep(&duration, NULL);
        CHECK(atomic_load(&state.calls) == 0);
    }
    CHECK(AudioUnitUninitialize(unit) == noErr && AudioComponentInstanceDispose(unit) == noErr);
    CHECK([session setActive:NO error:nil]);
    return 0;
}
