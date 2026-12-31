#ifndef MANSON_DISPLAY_ABI_H
#define MANSON_DISPLAY_ABI_H

#include <stdint.h>

#define MANSON_DISPLAY_WIDTH 320U
#define MANSON_DISPLAY_HEIGHT 200U
#define MANSON_DISPLAY_PITCH (MANSON_DISPLAY_WIDTH * sizeof(uint32_t))

enum manson_display_format {
    MANSON_DISPLAY_XRGB8888 = 1,
};

struct manson_display_info {
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint32_t format;
};

#endif
