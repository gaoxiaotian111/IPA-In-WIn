#pragma once
#include <stdint.h>

enum { IPAPointerEnabled = 7, IPAPointerSubscribe, IPAPointerNext };
enum { IPAPointerDown = 1, IPAPointerMove, IPAPointerUp, IPAPointerCancel };
typedef struct {
    double x, y; // normalized to the DXGI client area, origin at top left
    uint64_t timestamp; // guest mach_absolute_time units
    uint32_t phase, reserved;
} IPAPointerEvent;
