#include <AudioToolbox/AudioToolbox.h>
#include <mach/mach_time.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "audio_bridge.h"

extern uint64_t ipa_bridge(uint64_t op, uint64_t a0, uint64_t a1, uint64_t a2);
extern uint64_t IPAShimAbiVersion;


// AudioToolbox's SDK headers define the RemoteIO buses and public AUv2 ABI.
// Only Apple's RemoteIO output is replaced. Other components retain their
// system implementation, including codecs and AudioFile.
static const AudioComponentDescription remote_description = {
    .componentType = kAudioUnitType_Output,
    .componentSubType = kAudioUnitSubType_RemoteIO,
    .componentManufacturer = kAudioUnitManufacturer_Apple,
};

enum { MaxFrames = 4096, MaxChannels = 2 };

typedef struct RemoteOutput {
    struct RemoteOutput *next;
    AudioStreamBasicDescription client, device;
    AURenderCallbackStruct callback;
    UInt32 max_frames, frames, enabled;
    bool initialized, joinable;
    atomic_bool running, stopping;
    uint64_t stream;
    pthread_t thread;
    void *samples;
    float *interleaved;
} RemoteOutput;

static pthread_mutex_t units_mutex = PTHREAD_MUTEX_INITIALIZER;
static RemoteOutput *units;

static AudioComponent remote_component(void) {
    return (AudioComponent)(uintptr_t)&remote_description;
}

static RemoteOutput *find_unit(AudioUnit handle) {
    for (RemoteOutput *unit = units; unit; unit = unit->next)
        if ((AudioUnit)unit == handle) return unit;
    return NULL;
}

static AudioStreamBasicDescription device_format(UInt32 rate) {
    return (AudioStreamBasicDescription){
        .mSampleRate = rate, .mFormatID = kAudioFormatLinearPCM,
        .mFormatFlags = kAudioFormatFlagsNativeFloatPacked,
        .mBytesPerPacket = sizeof(float) * MaxChannels, .mFramesPerPacket = 1,
        .mBytesPerFrame = sizeof(float) * MaxChannels, .mChannelsPerFrame = MaxChannels,
        .mBitsPerChannel = 8 * sizeof(float),
    };
}

static AudioComponent find_component(AudioComponent prior, const AudioComponentDescription *desc) {
    if (prior == remote_component()) return NULL;
    if (IPAShimAbiVersion && !prior && desc &&
        desc->componentSubType == kAudioUnitSubType_RemoteIO &&
        (!desc->componentType || desc->componentType == kAudioUnitType_Output) &&
        (!desc->componentManufacturer || desc->componentManufacturer == kAudioUnitManufacturer_Apple) &&
        !(desc->componentFlags & desc->componentFlagsMask)) return remote_component();
    return AudioComponentFindNext(prior, desc);
}

static OSStatus component_description(AudioComponent component, AudioComponentDescription *desc) {
    if (component != remote_component()) return AudioComponentGetDescription(component, desc);
    if (!desc) return kAudioUnitErr_InvalidParameter;
    *desc = remote_description;
    return noErr;
}

static OSStatus create_instance(AudioComponent component, AudioComponentInstance *instance) {
    if (component != remote_component()) return AudioComponentInstanceNew(component, instance);
    if (!instance) return kAudioUnitErr_InvalidParameter;
    *instance = NULL;
    UInt32 rate = (UInt32)ipa_bridge(IPAAudioRate, 0, 0, 0);
    if (!rate) return kAudioUnitErr_FailedInitialization;
    RemoteOutput *unit = calloc(1, sizeof(*unit));
    if (!unit) return kAudioUnitErr_FailedInitialization;
    unit->client = unit->device = device_format(rate);
    unit->enabled = 1;
    unit->max_frames = MaxFrames;
    atomic_init(&unit->running, false);
    atomic_init(&unit->stopping, false);
    pthread_mutex_lock(&units_mutex);
    unit->next = units;
    units = unit;
    *instance = (AudioUnit)unit;
    pthread_mutex_unlock(&units_mutex);
    return noErr;
}

static bool supports_format(const AudioStreamBasicDescription *format) {
    const UInt32 flags = format->mFormatFlags;
    if (!isfinite(format->mSampleRate) || format->mSampleRate < 8000 || format->mSampleRate > 192000 ||
        (double)(UInt32)format->mSampleRate != format->mSampleRate ||
        format->mFormatID != kAudioFormatLinearPCM || format->mChannelsPerFrame < 1 ||
        format->mChannelsPerFrame > MaxChannels || format->mFramesPerPacket != 1) return false;
    if (!(flags & kAudioFormatFlagIsPacked) ||
        (flags & ~(kAudioFormatFlagIsFloat | kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked |
                   kAudioFormatFlagIsNonInterleaved | kAudioFormatFlagIsNonMixable))) return false;
    if (flags & kAudioFormatFlagIsFloat) {
        if ((flags & kAudioFormatFlagIsSignedInteger) || format->mBitsPerChannel != 32) return false;
    } else if (!(flags & kAudioFormatFlagIsSignedInteger) || format->mBitsPerChannel != 16) {
        return false;
    }
    const UInt32 channels = flags & kAudioFormatFlagIsNonInterleaved ? 1 : format->mChannelsPerFrame;
    const UInt32 bytes = channels * (format->mBitsPerChannel / 8);
    return format->mBytesPerFrame == bytes && format->mBytesPerPacket == bytes;
}

static OSStatus output_property(RemoteOutput *unit, AudioUnitPropertyID id, AudioUnitScope scope,
                                AudioUnitElement bus, void **data, UInt32 *size, Boolean *writable) {
    *writable = false;
    switch (id) {
    case kAudioUnitProperty_StreamFormat:
    case kAudioUnitProperty_SampleRate:
        if (scope != kAudioUnitScope_Input && scope != kAudioUnitScope_Output) return kAudioUnitErr_InvalidScope;
        if (bus != 0) return kAudioUnitErr_InvalidElement;
        AudioStreamBasicDescription *format = scope == kAudioUnitScope_Input ? &unit->client : &unit->device;
        *data = id == kAudioUnitProperty_StreamFormat ? (void *)format : &format->mSampleRate;
        *size = id == kAudioUnitProperty_StreamFormat ? sizeof(*format) : sizeof(format->mSampleRate);
        *writable = scope == kAudioUnitScope_Input;
        return noErr;
    case kAudioUnitProperty_SetRenderCallback:
        if (scope != kAudioUnitScope_Input && scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (bus != 0) return kAudioUnitErr_InvalidElement;
        *data = &unit->callback;
        *size = sizeof(unit->callback);
        *writable = true;
        return noErr;
    case kAudioUnitProperty_MaximumFramesPerSlice:
        if (scope != kAudioUnitScope_Global) return kAudioUnitErr_InvalidScope;
        if (bus != 0) return kAudioUnitErr_InvalidElement;
        *data = &unit->max_frames;
        *size = sizeof(unit->max_frames);
        *writable = true;
        return noErr;
    case kAudioOutputUnitProperty_EnableIO:
    case kAudioOutputUnitProperty_HasIO:
        if (scope != kAudioUnitScope_Input && scope != kAudioUnitScope_Output) return kAudioUnitErr_InvalidScope;
        if (bus != (scope == kAudioUnitScope_Input ? 1 : 0)) return kAudioUnitErr_InvalidElement;
        static const UInt32 unavailable = 0, available = 1;
        *data = bus == 1 ? (void *)&unavailable : id == kAudioOutputUnitProperty_HasIO ?
            (void *)&available : &unit->enabled;
        *size = sizeof(UInt32);
        *writable = id == kAudioOutputUnitProperty_EnableIO;
        return noErr;
    default:
        return kAudioUnitErr_InvalidProperty;
    }
}

static OSStatus property_info(AudioUnit handle, AudioUnitPropertyID id, AudioUnitScope scope,
                             AudioUnitElement bus, UInt32 *size, Boolean *writable) {
    pthread_mutex_lock(&units_mutex);
    RemoteOutput *unit = find_unit(handle);
    if (!unit) {
        pthread_mutex_unlock(&units_mutex);
        return AudioUnitGetPropertyInfo(handle, id, scope, bus, size, writable);
    }
    void *value;
    UInt32 actual;
    Boolean can_write;
    OSStatus status = output_property(unit, id, scope, bus, &value, &actual, &can_write);
    if (!status) {
        if (size) *size = actual;
        if (writable) *writable = can_write;
    }
    pthread_mutex_unlock(&units_mutex);
    return status;
}

static OSStatus get_property(AudioUnit handle, AudioUnitPropertyID id, AudioUnitScope scope,
                            AudioUnitElement bus, void *data, UInt32 *size) {
    pthread_mutex_lock(&units_mutex);
    RemoteOutput *unit = find_unit(handle);
    if (!unit) {
        pthread_mutex_unlock(&units_mutex);
        return AudioUnitGetProperty(handle, id, scope, bus, data, size);
    }
    void *value;
    UInt32 actual;
    Boolean writable;
    const UInt32 running = atomic_load(&unit->running);
    OSStatus status;
    if (id == kAudioOutputUnitProperty_IsRunning && scope == kAudioUnitScope_Global && bus == 0) {
        value = (void *)&running;
        actual = sizeof(running);
        status = noErr;
    } else {
        status = output_property(unit, id, scope, bus, &value, &actual, &writable);
    }
    if (!status) {
        if (!size || !data || *size < actual) status = kAudioUnitErr_InvalidParameter;
        else {
            memcpy(data, value, actual);
            *size = actual;
        }
    }
    pthread_mutex_unlock(&units_mutex);
    return status;
}

static OSStatus set_property(AudioUnit handle, AudioUnitPropertyID id, AudioUnitScope scope,
                            AudioUnitElement bus, const void *data, UInt32 size) {
    pthread_mutex_lock(&units_mutex);
    RemoteOutput *unit = find_unit(handle);
    if (!unit) {
        pthread_mutex_unlock(&units_mutex);
        return AudioUnitSetProperty(handle, id, scope, bus, data, size);
    }
    void *value;
    UInt32 expected;
    Boolean writable;
    OSStatus status = output_property(unit, id, scope, bus, &value, &expected, &writable);
    if (!status) {
        if (!writable) status = kAudioUnitErr_PropertyNotWritable;
        else if (unit->joinable || (unit->initialized && id != kAudioUnitProperty_SetRenderCallback))
            status = kAudioUnitErr_Initialized;
        else if (size != expected || !data) status = kAudioUnitErr_InvalidPropertyValue;
        else if (id == kAudioOutputUnitProperty_EnableIO && bus == 1) {
            if (*(const UInt32 *)data) status = kAudioUnitErr_PropertyNotWritable;
        } else if (id == kAudioUnitProperty_StreamFormat || id == kAudioUnitProperty_SampleRate) {
            AudioStreamBasicDescription format = unit->client;
            if (id == kAudioUnitProperty_StreamFormat) memcpy(&format, data, size);
            else memcpy(&format.mSampleRate, data, size);
            if (!supports_format(&format)) status = kAudioUnitErr_FormatNotSupported;
            else unit->client = format;
        } else if (id == kAudioUnitProperty_MaximumFramesPerSlice &&
                   (*(const UInt32 *)data < 1 || *(const UInt32 *)data > MaxFrames)) {
            status = kAudioUnitErr_InvalidPropertyValue;
        } else if (id == kAudioOutputUnitProperty_EnableIO && *(const UInt32 *)data > 1) {
            status = kAudioUnitErr_InvalidPropertyValue;
        } else {
            memcpy(value, data, size);
        }
    }
    if (status) fprintf(stderr, "[audio] RemoteIO cannot set property %u (%u, %u): %d\n",
                        (unsigned)id, (unsigned)scope, (unsigned)bus, (int)status);
    pthread_mutex_unlock(&units_mutex);
    return status;
}

static OSStatus initialize(AudioUnit handle) {
    pthread_mutex_lock(&units_mutex);
    RemoteOutput *unit = find_unit(handle);
    if (!unit) {
        pthread_mutex_unlock(&units_mutex);
        return AudioUnitInitialize(handle);
    }
    unit->initialized = true;
    pthread_mutex_unlock(&units_mutex);
    return noErr;
}

static void *render_output(void *argument) {
    RemoteOutput *unit = argument;
    const UInt32 channels = unit->client.mChannelsPerFrame;
    const UInt32 count = unit->client.mFormatFlags & kAudioFormatFlagIsNonInterleaved ? channels : 1;
    const bool floats = unit->client.mFormatFlags & kAudioFormatFlagIsFloat;
    const UInt32 bytes = unit->frames * unit->client.mBytesPerFrame;
    uint64_t cursor = 0;
    pthread_setname_np("IPA audio output");
    while (!atomic_load(&unit->stopping)) {
        // The SDK's AudioBufferList has trailing, variable-size AudioBuffers.
        union {
            AudioBufferList list;
            char storage[offsetof(AudioBufferList, mBuffers) + MaxChannels * sizeof(AudioBuffer)];
        } buffers = {0};
        buffers.list.mNumberBuffers = count;
        AudioBuffer *buffers_data = (AudioBuffer *)(buffers.storage + offsetof(AudioBufferList, mBuffers));
        memset(unit->samples, 0, (size_t)bytes * count);
        for (UInt32 ch = 0; ch < count; ++ch)
            buffers_data[ch] = (AudioBuffer){channels / count, bytes, (char *)unit->samples + ch * bytes};
        AudioTimeStamp time = {.mSampleTime = (Float64)cursor, .mHostTime = mach_absolute_time(),
                               .mFlags = kAudioTimeStampSampleTimeValid | kAudioTimeStampHostTimeValid};
        AudioUnitRenderActionFlags flags = 0;
        OSStatus status = unit->callback.inputProc(unit->callback.inputProcRefCon, &flags, &time,
                                                   0, unit->frames, &buffers.list);
        if (status || (flags & kAudioUnitRenderAction_OutputIsSilence)) {
            memset(unit->interleaved, 0, unit->frames * channels * sizeof(float));
        } else {
            for (UInt32 f = 0; f < unit->frames; ++f) {
                for (UInt32 ch = 0; ch < channels; ++ch) {
                    AudioBuffer *source = &buffers_data[count == 1 ? 0 : ch];
                    const UInt32 index = count == 1 ? f * channels + ch : f;
                    float sample = 0;
                    if (source->mData && (index + 1) * (unit->client.mBitsPerChannel / 8) <= source->mDataByteSize)
                        sample = floats ? ((const float *)source->mData)[index] :
                            ((const int16_t *)source->mData)[index] / 32768.0f;
                    unit->interleaved[f * channels + ch] = sample;
                }
            }
        }
        if (atomic_load(&unit->stopping) ||
            !ipa_bridge(IPAAudioWrite, unit->stream, (uintptr_t)unit->interleaved, unit->frames)) break;
        cursor += unit->frames;
    }
    atomic_store(&unit->running, false);
    return NULL;
}

static OSStatus start(AudioUnit handle) {
    pthread_mutex_lock(&units_mutex);
    RemoteOutput *unit = find_unit(handle);
    if (!unit) {
        pthread_mutex_unlock(&units_mutex);
        return AudioOutputUnitStart(handle);
    }
    OSStatus status = noErr;
    if (!unit->initialized) status = kAudioUnitErr_Uninitialized;
    else if (atomic_load(&unit->stopping)) status = kAudioUnitErr_CannotDoInCurrentContext;
    else if (unit->joinable) status = atomic_load(&unit->running) ? noErr : kAudioUnitErr_FailedInitialization;
    else if (!unit->enabled || !unit->callback.inputProc) status = kAudioUnitErr_NoConnection;
    else {
        unit->frames = unit->max_frames < IPA_AUDIO_PREFERRED_FRAMES ? unit->max_frames : IPA_AUDIO_PREFERRED_FRAMES;
        unit->samples = calloc(unit->frames * unit->client.mChannelsPerFrame, unit->client.mBitsPerChannel / 8);
        unit->interleaved = calloc(unit->frames * unit->client.mChannelsPerFrame, sizeof(float));
        if (unit->samples && unit->interleaved)
            unit->stream = ipa_bridge(IPAAudioOpen, (uint64_t)unit->client.mSampleRate,
                                      unit->client.mChannelsPerFrame, unit->frames);
        if (unit->stream) {
            atomic_store(&unit->running, true);
            unit->joinable = pthread_create(&unit->thread, NULL, render_output, unit) == 0;
        }
        if (!unit->joinable) {
            if (unit->stream) ipa_bridge(IPAAudioClose, unit->stream, 0, 0);
            atomic_store(&unit->running, false);
            unit->stream = 0;
            free(unit->interleaved);
            free(unit->samples);
            unit->interleaved = unit->samples = NULL;
            status = kAudioUnitErr_FailedInitialization;
        }
    }
    pthread_mutex_unlock(&units_mutex);
    return status;
}

// Called with the unit list locked. Drop the lock while joining so render
// callbacks can query their AudioUnit. During that interval control calls
// see stopping=true and cannot free or restart the unit.
static OSStatus stop_locked(RemoteOutput *unit) {
    if (!unit->joinable) return noErr;
    if (atomic_load(&unit->stopping) || pthread_equal(pthread_self(), unit->thread))
        return kAudioUnitErr_CannotDoInCurrentContext;
    atomic_store(&unit->stopping, true);
    pthread_mutex_unlock(&units_mutex);
    ipa_bridge(IPAAudioClose, unit->stream, 0, 0);
    pthread_join(unit->thread, NULL);
    pthread_mutex_lock(&units_mutex);
    unit->joinable = false;
    unit->stream = 0;
    free(unit->interleaved);
    free(unit->samples);
    unit->interleaved = unit->samples = NULL;
    atomic_store(&unit->stopping, false);
    return noErr;
}

static OSStatus stop(AudioUnit handle) {
    pthread_mutex_lock(&units_mutex);
    RemoteOutput *unit = find_unit(handle);
    OSStatus status = unit ? stop_locked(unit) : noErr;
    pthread_mutex_unlock(&units_mutex);
    return unit ? status : AudioOutputUnitStop(handle);
}

static OSStatus uninitialize(AudioUnit handle) {
    pthread_mutex_lock(&units_mutex);
    RemoteOutput *unit = find_unit(handle);
    OSStatus status = unit ? stop_locked(unit) : noErr;
    if (unit && !status) unit->initialized = false;
    pthread_mutex_unlock(&units_mutex);
    return unit ? status : AudioUnitUninitialize(handle);
}

static OSStatus dispose(AudioComponentInstance handle) {
    pthread_mutex_lock(&units_mutex);
    RemoteOutput *unit = find_unit(handle);
    OSStatus status = unit ? stop_locked(unit) : noErr;
    if (unit && !status) {
        RemoteOutput **link = &units;
        while (*link != unit) link = &(*link)->next;
        *link = unit->next;
    }
    pthread_mutex_unlock(&units_mutex);
    if (!unit) return AudioComponentInstanceDispose(handle);
    if (!status) free(unit);
    return status;
}

static OSStatus render(AudioUnit handle, AudioUnitRenderActionFlags *flags, const AudioTimeStamp *time,
                       UInt32 bus, UInt32 frames, AudioBufferList *data) {
    pthread_mutex_lock(&units_mutex);
    RemoteOutput *unit = find_unit(handle);
    pthread_mutex_unlock(&units_mutex);
    return unit ? kAudioUnitErr_InvalidElement : AudioUnitRender(handle, flags, time, bus, frames, data);
}


__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *replacement; const void *original; } bindings[] = {
    {(const void *)find_component, (const void *)AudioComponentFindNext},
    {(const void *)component_description, (const void *)AudioComponentGetDescription},
    {(const void *)create_instance, (const void *)AudioComponentInstanceNew},
    {(const void *)dispose, (const void *)AudioComponentInstanceDispose},
    {(const void *)initialize, (const void *)AudioUnitInitialize},
    {(const void *)uninitialize, (const void *)AudioUnitUninitialize},
    {(const void *)property_info, (const void *)AudioUnitGetPropertyInfo},
    {(const void *)get_property, (const void *)AudioUnitGetProperty},
    {(const void *)set_property, (const void *)AudioUnitSetProperty},
    {(const void *)start, (const void *)AudioOutputUnitStart},
    {(const void *)stop, (const void *)AudioOutputUnitStop},
    {(const void *)render, (const void *)AudioUnitRender},
};
