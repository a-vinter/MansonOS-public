#ifndef MANSON_INPUT_ABI_H
#define MANSON_INPUT_ABI_H

#include <stdint.h>

enum manson_input_event_type {
    INPUT_EVENT_KEY = 1,
    INPUT_EVENT_POINTER_MOTION = 2,
    INPUT_EVENT_POINTER_BUTTON = 3,
};

enum manson_input_pointer_button {
    INPUT_POINTER_BUTTON_LEFT = 1,
    INPUT_POINTER_BUTTON_RIGHT = 2,
    INPUT_POINTER_BUTTON_MIDDLE = 3,
};

enum manson_input_switch_state {
    INPUT_SWITCH_RELEASED = 0,
    INPUT_SWITCH_PRESSED = 1,
    INPUT_SWITCH_REPEAT = 2,
};

/* Transport-neutral HID keyboard usage values.  Existing numeric assignments
 * are part of the native input ABI; future keys extend this namespace. */
enum manson_input_key_code {
    INPUT_KEY_NONE = 0x00,
    INPUT_KEY_A = 0x04, INPUT_KEY_Z = 0x1d,
    INPUT_KEY_1 = 0x1e, INPUT_KEY_0 = 0x27,
    INPUT_KEY_ENTER = 0x28, INPUT_KEY_ESCAPE = 0x29,
    INPUT_KEY_BACKSPACE = 0x2a, INPUT_KEY_TAB = 0x2b,
    INPUT_KEY_SPACE = 0x2c, INPUT_KEY_MINUS = 0x2d,
    INPUT_KEY_EQUAL = 0x2e, INPUT_KEY_LEFT_BRACKET = 0x2f,
    INPUT_KEY_RIGHT_BRACKET = 0x30, INPUT_KEY_BACKSLASH = 0x31,
    INPUT_KEY_SEMICOLON = 0x33, INPUT_KEY_APOSTROPHE = 0x34,
    INPUT_KEY_GRAVE = 0x35, INPUT_KEY_COMMA = 0x36,
    INPUT_KEY_PERIOD = 0x37, INPUT_KEY_SLASH = 0x38,
    INPUT_KEY_CAPS_LOCK = 0x39,
    INPUT_KEY_RIGHT = 0x4f, INPUT_KEY_LEFT = 0x50,
    INPUT_KEY_DOWN = 0x51, INPUT_KEY_UP = 0x52,
    INPUT_KEY_LEFT_CTRL = 0xe0, INPUT_KEY_LEFT_SHIFT = 0xe1,
    INPUT_KEY_LEFT_ALT = 0xe2, INPUT_KEY_RIGHT_CTRL = 0xe4,
    INPUT_KEY_RIGHT_SHIFT = 0xe5, INPUT_KEY_RIGHT_ALT = 0xe6,
};

enum manson_input_modifier_bits {
    INPUT_MOD_SHIFT = 1U << 0,
    INPUT_MOD_CTRL = 1U << 1,
    INPUT_MOD_ALT = 1U << 2,
    INPUT_MOD_SUPER = 1U << 3,
    INPUT_MOD_CAPS_LOCK = 1U << 4,
    INPUT_MOD_NUM_LOCK = 1U << 5,
};

/* Native semantic-input record.  reserved is zero on kernel output. */
struct manson_input_event {
    uint16_t type;
    uint16_t code;
    uint16_t state;
    uint16_t reserved;
    uint32_t modifiers;
    int32_t x;
    int32_t y;
};

#endif
