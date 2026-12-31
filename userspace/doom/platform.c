#include <manson/runtime.h>
#include <manson/input_abi.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "doomgeneric.h"
#include "doomkeys.h"
#include "d_event.h"

#define NS_PER_MS UINT64_C(1000000)
#define NS_PER_SECOND UINT64_C(1000000000)
#define DOOM_WAD_PATH "/disk/DOOM1.WAD"

static bool display_owned;
static bool input_owned;
static bool engine_witnessed;
static bool input_witnessed;
static bool mouse_motion_witnessed;
static bool mouse_button_witnessed;
static uint8_t mouse_buttons;
static uint64_t performance_start;
static uint64_t performance_frames;

static void platform_release(void) {
    if (input_owned) {
        (void)manson_input_release();
        input_owned = false;
    }
    if (display_owned) {
        (void)manson_display_release();
        display_owned = false;
    }
}

static void platform_fatal(const char *reason) {
    fprintf(stderr, "USERSPACE DOOM fatal=%s\n", reason);
    platform_release();
    exit(1);
}

void DG_Init(void) {
    struct manson_display_info info;
    if (manson_display_acquire() != 0) platform_fatal("display-acquire");
    display_owned = true;
    if (manson_display_info(&info) != 0 || info.width != 320 ||
        info.height != 200 || info.pitch != 1280 ||
        info.format != MANSON_DISPLAY_XRGB8888)
        platform_fatal("display-info");
    if (manson_input_acquire() != 0) platform_fatal("input-acquire");
    input_owned = true;
    performance_start = 0;
    performance_frames = 0;
    printf("USERSPACE DOOM display=320x200 input=owned\n");
    printf("USERSPACE DOOM controls=wasd+mouse lmb=fire rmb=forward mmb=use novert=1\n");
}

void DG_DrawFrame(void) {
    if (!DG_ScreenBuffer ||
        manson_display_present(DG_ScreenBuffer, 320, 200, 1280) != 0)
        platform_fatal("display-present");
    if (!engine_witnessed) {
        printf("USERSPACE DOOM engine=running\n");
        engine_witnessed = true;
    }

    uint64_t now = manson_monotonic_ns();
    if (!performance_start) {
        /* DG_Init runs before the engine spends time loading the WAD.  Start
         * the FPS interval at the first frame instead, otherwise that startup
         * latency is charged to frame one and integer FPS can be reported as
         * zero even though rendering is healthy. */
        performance_start = now;
        performance_frames = 1;
        return;
    }

    performance_frames++;
    uint64_t elapsed = now - performance_start;
    if (elapsed >= NS_PER_SECOND) {
        uint64_t fps = performance_frames * NS_PER_SECOND / elapsed;
        printf("DOOM-PERF frames=%llu elapsed_ns=%llu fps=%llu\n",
               (unsigned long long)performance_frames,
               (unsigned long long)elapsed, (unsigned long long)fps);
        performance_start = now;
        performance_frames = 0;
    }
}

void DG_SleepMs(uint32_t milliseconds) {
    if (milliseconds &&
        manson_sleep_ns((uint64_t)milliseconds * NS_PER_MS) != 0)
        platform_fatal("sleep");
}

uint32_t DG_GetTicksMs(void) {
    return (uint32_t)(manson_monotonic_ns() / NS_PER_MS);
}

static unsigned char key_to_doom(uint16_t code) {
    enum {
        INPUT_KEY_W = INPUT_KEY_A + ('w' - 'a'),
        INPUT_KEY_S = INPUT_KEY_A + ('s' - 'a'),
        INPUT_KEY_D = INPUT_KEY_A + ('d' - 'a'),
        INPUT_KEY_E = INPUT_KEY_A + ('e' - 'a'),
    };

    /* Keep the original arrow bindings, but make the left-hand WASD cluster
     * directly useful for Doom without modifying the pinned engine sources.
     * A/D are true strafe keys because horizontal mouse motion owns turning. */
    switch (code) {
        case INPUT_KEY_W: return KEY_UPARROW;
        case INPUT_KEY_S: return KEY_DOWNARROW;
        case INPUT_KEY_A: return KEY_STRAFE_L;
        case INPUT_KEY_D: return KEY_STRAFE_R;
        case INPUT_KEY_E: return KEY_USE;
        default: break;
    }
    if (code >= INPUT_KEY_A && code <= INPUT_KEY_Z)
        return (unsigned char)('a' + code - INPUT_KEY_A);
    if (code >= INPUT_KEY_1 && code < INPUT_KEY_0)
        return (unsigned char)('1' + code - INPUT_KEY_1);
    switch (code) {
        case INPUT_KEY_0: return '0';
        case INPUT_KEY_ENTER: return KEY_ENTER;
        case INPUT_KEY_ESCAPE: return KEY_ESCAPE;
        case INPUT_KEY_BACKSPACE: return KEY_BACKSPACE;
        case INPUT_KEY_TAB: return KEY_TAB;
        case INPUT_KEY_SPACE: return KEY_USE;
        case INPUT_KEY_MINUS: return KEY_MINUS;
        case INPUT_KEY_EQUAL: return KEY_EQUALS;
        case INPUT_KEY_RIGHT: return KEY_RIGHTARROW;
        case INPUT_KEY_LEFT: return KEY_LEFTARROW;
        case INPUT_KEY_DOWN: return KEY_DOWNARROW;
        case INPUT_KEY_UP: return KEY_UPARROW;
        case INPUT_KEY_LEFT_CTRL:
        case INPUT_KEY_RIGHT_CTRL: return KEY_FIRE;
        case INPUT_KEY_LEFT_SHIFT:
        case INPUT_KEY_RIGHT_SHIFT: return KEY_RSHIFT;
        case INPUT_KEY_LEFT_ALT:
        case INPUT_KEY_RIGHT_ALT: return KEY_RALT;
        default: return 0;
    }
}

static bool update_mouse_button(const struct manson_input_event *input) {
    uint8_t bit = 0;

    /* One-hand mouse layout:
     *   LMB -> fire       (Doom mouse button 0)
     *   RMB -> forward    (Doom mouse button 2)
     *   MMB -> use/open   (synthetic KEY_USE)
     *
     * Vanilla Doom assigns RMB to the strafe modifier and MMB to forward.
     * That is a poor captured-mouse layout when the mouse is the primary
     * movement device, so translate at the platform boundary instead of
     * editing the pinned engine. */
    if (input->code == INPUT_POINTER_BUTTON_LEFT) {
        bit = 1U << 0;
    } else if (input->code == INPUT_POINTER_BUTTON_RIGHT) {
        bit = 1U << 2;
    } else if (input->code == INPUT_POINTER_BUTTON_MIDDLE) {
        event_t event = {
            .type = input->state == INPUT_SWITCH_RELEASED
                        ? ev_keyup : ev_keydown,
            .data1 = KEY_USE,
        };
        D_PostEvent(&event);
        return false;
    } else {
        return false;
    }

    if (input->state == INPUT_SWITCH_RELEASED)
        mouse_buttons &= (uint8_t)~bit;
    else
        mouse_buttons |= bit;

    if (!mouse_button_witnessed) {
        printf("USERSPACE DOOM mouse=button code=%u state=%u buttons=%u\n",
               (unsigned)input->code, (unsigned)input->state,
               (unsigned)mouse_buttons);
        mouse_button_witnessed = true;
    }
    return true;
}

static void post_mouse_event(int32_t dx, int32_t raw_dy, bool changed) {
    if (!changed && !dx && !raw_dy) return;

    if (!mouse_motion_witnessed && (dx || raw_dy)) {
        printf("USERSPACE DOOM mouse=motion dx=%d dy=%d\n", dx, raw_dy);
        mouse_motion_witnessed = true;
    }

    event_t event = {
        .type = ev_mouse,
        .data1 = mouse_buttons,
        .data2 = dx,
        /* Vanilla Doom maps vertical mouse motion to forward/backward.
         * For a captured desktop mouse that feels like movement after the
         * hand has stopped, especially when input was queued between tics.
         * Keep the native Y delta for the ABI/witness, but use novert-style
         * gameplay semantics until true freelook exists. */
        .data3 = 0,
        .data4 = 0,
    };
    D_PostEvent(&event);
}

int DG_GetKey(int *pressed, unsigned char *key) {
    int32_t mouse_dx = 0;
    int32_t mouse_dy = 0;
    bool mouse_changed = false;

    for (;;) {
        struct manson_input_event event;
        int64_t count = manson_input_poll(&event, 1);
        if (count < 0) platform_fatal("input-poll");
        if (count == 0) {
            post_mouse_event(mouse_dx, mouse_dy, mouse_changed);
            return 0;
        }

        if (event.type == INPUT_EVENT_POINTER_MOTION) {
            /* The kernel ingress queue is bounded to 256 records, so the
             * accumulated PS/2 range is safely inside int32_t.  Coalescing is
             * essential because Doom samples input at 35 Hz; consuming only
             * one packet per tic creates seconds of stale-motion latency. */
            mouse_dx += event.x;
            mouse_dy += event.y;
            mouse_changed = true;
            continue;
        }
        if (event.type == INPUT_EVENT_POINTER_BUTTON) {
            mouse_changed |= update_mouse_button(&event);
            continue;
        }
        if (event.type != INPUT_EVENT_KEY) continue;

        unsigned char mapped = key_to_doom(event.code);
        if (!mapped) continue;
        post_mouse_event(mouse_dx, mouse_dy, mouse_changed);
        *pressed = event.state != INPUT_SWITCH_RELEASED;
        *key = mapped;
        if (!input_witnessed) {
            printf("USERSPACE DOOM input=consumed code=%u state=%u key=%u\n",
                   (unsigned)event.code, (unsigned)event.state,
                   (unsigned)mapped);
            input_witnessed = true;
        }
        return 1;
    }
}

void DG_SetWindowTitle(const char *title) { (void)title; }

long doom_main(void) {
    FILE *wad = fopen(DOOM_WAD_PATH, "rb");
    if (!wad) {
        fprintf(stderr, "USERSPACE DOOM wad=%s opened=fail\n", DOOM_WAD_PATH);
        return 2;
    }
    fclose(wad);
    printf("USERSPACE DOOM wad=%s opened=ok\n", DOOM_WAD_PATH);

    char *argv[] = {
        "doom", "-iwad", DOOM_WAD_PATH, "-warp", "1", "1",
        "-skill", "3", "-nosound", "-nomusic", "-nosfx", "-nogui",
    };
    doomgeneric_Create((int)(sizeof(argv) / sizeof(argv[0])), argv);
    for (;;) doomgeneric_Tick();
}
