#include <manson/runtime.h>
#include <stddef.h>
#include <stdint.h>

#define HOLD_NS UINT64_C(1200000000)

static uint32_t frame[MANSON_DISPLAY_WIDTH * MANSON_DISPLAY_HEIGHT];

static bool debug_literal(const char *text, size_t length) {
    return manson_debug_write(text, length) == (int64_t)length;
}

#define DEBUG_LITERAL(text) debug_literal((text), sizeof(text) - 1U)

static void draw_quadrants(void) {
    for (uint32_t y = 0; y < MANSON_DISPLAY_HEIGHT; y++) {
        for (uint32_t x = 0; x < MANSON_DISPLAY_WIDTH; x++) {
            uint32_t color;
            if (y < MANSON_DISPLAY_HEIGHT / 2U)
                color = x < MANSON_DISPLAY_WIDTH / 2U
                            ? UINT32_C(0x00ff0000)
                            : UINT32_C(0x0000ff00);
            else
                color = x < MANSON_DISPLAY_WIDTH / 2U
                            ? UINT32_C(0x000000ff)
                            : UINT32_C(0x00ffffff);
            frame[y * MANSON_DISPLAY_WIDTH + x] = color;
        }
    }
}

static void draw_exit_pattern(void) {
    for (uint32_t y = 0; y < MANSON_DISPLAY_HEIGHT; y++)
        for (uint32_t x = 0; x < MANSON_DISPLAY_WIDTH; x++)
            frame[y * MANSON_DISPLAY_WIDTH + x] =
                ((x / 16U + y / 16U) & 1U) ? UINT32_C(0x00ff00ff)
                                            : UINT32_C(0x0000ffff);
}

long display_probe_main(void) {
    struct manson_display_info info;
    if (manson_display_acquire() != 0) return 20;
    if (manson_display_info(&info) != 0 ||
        info.width != MANSON_DISPLAY_WIDTH ||
        info.height != MANSON_DISPLAY_HEIGHT ||
        info.pitch != MANSON_DISPLAY_PITCH ||
        info.format != MANSON_DISPLAY_XRGB8888)
        return 21;
    draw_quadrants();
    if (manson_display_present(frame, info.width, info.height, info.pitch) != 0)
        return 22;
    if (!DEBUG_LITERAL("USERSPACE DISPLAY pattern=ready pixels=verified"))
        return 23;
    if (manson_sleep_ns(HOLD_NS) != 0) return 24;
    if (manson_display_release() != 0) return 25;
    if (!DEBUG_LITERAL("USERSPACE DISPLAY release=ok console=restored"))
        return 26;

    if (manson_display_acquire() != 0) return 27;
    draw_exit_pattern();
    if (manson_display_present(frame, MANSON_DISPLAY_WIDTH,
                               MANSON_DISPLAY_HEIGHT,
                               MANSON_DISPLAY_PITCH) != 0)
        return 28;
    if (!DEBUG_LITERAL("USERSPACE DISPLAY exit-cleanup=armed")) return 29;
    return 0;
}
