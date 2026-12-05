#pragma once

#define IPA_AUDIO_PREFERRED_FRAMES 512

// The guest sends interleaved Float32 PCM. Open returns a process-local stream
// ID (zero on failure). Write and Close return 1 on success, 0 on failure.
enum IPAAudioOp {
    IPAAudioOpen = 120,  // sample rate, channel count, frames per block
    IPAAudioWrite,       // stream ID, guest address, frame count
    IPAAudioClose,       // stream ID
    IPAAudioRate,        // nominal sample rate of the default playback device
};
