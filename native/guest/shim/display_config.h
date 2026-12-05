// Host/guest IPAShim wire format, immutable for one launch.
#pragma once
#include <stdint.h>
#include <string.h>
typedef struct {
    uint32_t width_points, height_points, scale, refresh_hz;
    uint32_t display_id, configuration_seed;
    char name[32];
    char device_name[96];
    char unique_id[37];
    uint32_t unlock_frame_rate; // user setting: ignore the app's own frame rate limit
    uint32_t user_interface_idiom; // UIKit: phone=0, pad=1
    char product_type[32], hardware_model[32];
} IPADisplayConfig;

static inline int ipa_device_is_m2_ipad(const IPADisplayConfig *config) {
    return strcmp(config->product_type, "iPad14,3") == 0;
}
