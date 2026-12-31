#include <manson/interrupt.h>
#include <manson/io.h>
#include <manson/console.h>
#include <manson/input.h>
#include <manson/print.h>

struct keyboard_state {
    bool extended;
    uint8_t pause_bytes;
    bool left_shift, right_shift;
    bool left_ctrl, right_ctrl;
    bool left_alt, right_alt;
    bool caps_lock;
};

static struct keyboard_state keyboard_state;

void pic_keyboard_init(void) {
    outb(0x20, 0x11); io_wait(); outb(0xa0, 0x11); io_wait();
    outb(0x21, 0x20); io_wait(); outb(0xa1, 0x28); io_wait();
    outb(0x21, 4); io_wait(); outb(0xa1, 2); io_wait();
    outb(0x21, 1); io_wait(); outb(0xa1, 1); io_wait();
    outb(0x21, 0xff); outb(0xa1, 0xff);
    keyboard_state = (struct keyboard_state){0};
}

static uint16_t base_key(uint8_t code) {
    static const uint16_t keys[128] = {
        [0x01]=INPUT_KEY_ESCAPE,
        [0x02]=INPUT_KEY_1,[0x03]=INPUT_KEY_1+1,[0x04]=INPUT_KEY_1+2,
        [0x05]=INPUT_KEY_1+3,[0x06]=INPUT_KEY_1+4,[0x07]=INPUT_KEY_1+5,
        [0x08]=INPUT_KEY_1+6,[0x09]=INPUT_KEY_1+7,[0x0a]=INPUT_KEY_1+8,
        [0x0b]=INPUT_KEY_0,[0x0c]=INPUT_KEY_MINUS,[0x0d]=INPUT_KEY_EQUAL,
        [0x0e]=INPUT_KEY_BACKSPACE,[0x0f]=INPUT_KEY_TAB,
        [0x10]=INPUT_KEY_A+16,[0x11]=INPUT_KEY_A+22,[0x12]=INPUT_KEY_A+4,
        [0x13]=INPUT_KEY_A+17,[0x14]=INPUT_KEY_A+19,[0x15]=INPUT_KEY_A+24,
        [0x16]=INPUT_KEY_A+20,[0x17]=INPUT_KEY_A+8,[0x18]=INPUT_KEY_A+14,
        [0x19]=INPUT_KEY_A+15,[0x1a]=INPUT_KEY_LEFT_BRACKET,
        [0x1b]=INPUT_KEY_RIGHT_BRACKET,[0x1c]=INPUT_KEY_ENTER,
        [0x1d]=INPUT_KEY_LEFT_CTRL,[0x1e]=INPUT_KEY_A,
        [0x1f]=INPUT_KEY_A+18,[0x20]=INPUT_KEY_A+3,[0x21]=INPUT_KEY_A+5,
        [0x22]=INPUT_KEY_A+6,[0x23]=INPUT_KEY_A+7,[0x24]=INPUT_KEY_A+9,
        [0x25]=INPUT_KEY_A+10,[0x26]=INPUT_KEY_A+11,
        [0x27]=INPUT_KEY_SEMICOLON,[0x28]=INPUT_KEY_APOSTROPHE,
        [0x29]=INPUT_KEY_GRAVE,[0x2a]=INPUT_KEY_LEFT_SHIFT,
        [0x2b]=INPUT_KEY_BACKSLASH,[0x2c]=INPUT_KEY_A+25,
        [0x2d]=INPUT_KEY_A+23,[0x2e]=INPUT_KEY_A+2,[0x2f]=INPUT_KEY_A+21,
        [0x30]=INPUT_KEY_A+1,[0x31]=INPUT_KEY_A+13,[0x32]=INPUT_KEY_A+12,
        [0x33]=INPUT_KEY_COMMA,[0x34]=INPUT_KEY_PERIOD,[0x35]=INPUT_KEY_SLASH,
        [0x36]=INPUT_KEY_RIGHT_SHIFT,[0x38]=INPUT_KEY_LEFT_ALT,
        [0x39]=INPUT_KEY_SPACE,[0x3a]=INPUT_KEY_CAPS_LOCK,
    };
    return keys[code];
}

static uint16_t extended_key(uint8_t code) {
    switch (code) {
        case 0x1d: return INPUT_KEY_RIGHT_CTRL;
        case 0x38: return INPUT_KEY_RIGHT_ALT;
        case 0x48: return INPUT_KEY_UP;
        case 0x4b: return INPUT_KEY_LEFT;
        case 0x4d: return INPUT_KEY_RIGHT;
        case 0x50: return INPUT_KEY_DOWN;
        default: return INPUT_KEY_NONE;
    }
}

static uint32_t modifiers(const struct keyboard_state *state) {
    uint32_t value = 0;
    if (state->left_shift || state->right_shift) value |= INPUT_MOD_SHIFT;
    if (state->left_ctrl || state->right_ctrl) value |= INPUT_MOD_CTRL;
    if (state->left_alt || state->right_alt) value |= INPUT_MOD_ALT;
    if (state->caps_lock) value |= INPUT_MOD_CAPS_LOCK;
    return value;
}

static void update_modifier(struct keyboard_state *state, uint16_t key,
                            bool pressed) {
    switch (key) {
        case INPUT_KEY_LEFT_SHIFT: state->left_shift = pressed; break;
        case INPUT_KEY_RIGHT_SHIFT: state->right_shift = pressed; break;
        case INPUT_KEY_LEFT_CTRL: state->left_ctrl = pressed; break;
        case INPUT_KEY_RIGHT_CTRL: state->right_ctrl = pressed; break;
        case INPUT_KEY_LEFT_ALT: state->left_alt = pressed; break;
        case INPUT_KEY_RIGHT_ALT: state->right_alt = pressed; break;
        case INPUT_KEY_CAPS_LOCK:
            if (pressed) state->caps_lock = !state->caps_lock;
            break;
        default: break;
    }
}

static bool decode(struct keyboard_state *state, uint8_t byte,
                   struct input_event *event) {
    if (state->pause_bytes) {
        state->pause_bytes--;
        return false;
    }
    if (byte == 0xe0) {
        state->extended = true;
        return false;
    }
    if (byte == 0xe1) {
        state->extended = false;
        state->pause_bytes = 5;
        return false;
    }

    bool extended = state->extended;
    bool pressed = (byte & 0x80U) == 0;
    uint8_t code = byte & 0x7fU;
    uint16_t key = extended ? extended_key(code) : base_key(code);
    state->extended = false;
    if (key == INPUT_KEY_NONE)
        return false;

    update_modifier(state, key, pressed);
    *event = (struct input_event){
        .type = INPUT_EVENT_KEY,
        .code = key,
        .state = pressed ? INPUT_SWITCH_PRESSED : INPUT_SWITCH_RELEASED,
        .modifiers = modifiers(state),
    };
    return true;
}

void keyboard_irq(void) {
    uint8_t status = inb(0x64);
    if (!(status & BIT(0)) || (status & BIT(5)))
        return;
    struct input_event event;
    if (!decode(&keyboard_state, inb(0x60), &event))
        return;
    if (!input_publish(&event)) {
        char c;
        if (input_key_to_console_char(&event, &c))
            console_input_push(c);
    }
}

bool keyboard_getc(char *out) {
    return console_input_getc_nonblock(out);
}

static bool expect_key(struct keyboard_state *state, uint8_t byte,
                       uint16_t code, uint16_t action, uint32_t mods) {
    struct input_event event;
    return decode(state, byte, &event) && event.code == code &&
           event.state == action && event.modifiers == mods;
}

bool keyboard_selftest(void) {
    struct keyboard_state state = {0};
    struct input_event event;
    char c;

    if (!expect_key(&state, 0x1e, INPUT_KEY_A, INPUT_SWITCH_PRESSED, 0) ||
        !expect_key(&state, 0x9e, INPUT_KEY_A, INPUT_SWITCH_RELEASED, 0) ||
        !expect_key(&state, 0x2a, INPUT_KEY_LEFT_SHIFT,
                    INPUT_SWITCH_PRESSED, INPUT_MOD_SHIFT) ||
        !expect_key(&state, 0x36, INPUT_KEY_RIGHT_SHIFT,
                    INPUT_SWITCH_PRESSED, INPUT_MOD_SHIFT) ||
        !expect_key(&state, 0xaa, INPUT_KEY_LEFT_SHIFT,
                    INPUT_SWITCH_RELEASED, INPUT_MOD_SHIFT) ||
        !expect_key(&state, 0xb6, INPUT_KEY_RIGHT_SHIFT,
                    INPUT_SWITCH_RELEASED, 0))
        return false;

    if (!expect_key(&state, 0x1d, INPUT_KEY_LEFT_CTRL,
                    INPUT_SWITCH_PRESSED, INPUT_MOD_CTRL) ||
        !expect_key(&state, 0x9d, INPUT_KEY_LEFT_CTRL,
                    INPUT_SWITCH_RELEASED, 0) ||
        decode(&state, 0xe0, &event) ||
        !expect_key(&state, 0x38, INPUT_KEY_RIGHT_ALT,
                    INPUT_SWITCH_PRESSED, INPUT_MOD_ALT) ||
        decode(&state, 0xe0, &event) ||
        !expect_key(&state, 0xb8, INPUT_KEY_RIGHT_ALT,
                    INPUT_SWITCH_RELEASED, 0))
        return false;

    if (!expect_key(&state, 0x3a, INPUT_KEY_CAPS_LOCK,
                    INPUT_SWITCH_PRESSED, INPUT_MOD_CAPS_LOCK) ||
        !decode(&state, 0x1e, &event) ||
        !input_key_to_console_char(&event, &c) || c != 'A')
        return false;

    kprintf("TEST-DIAG input.ps2_set1 press_release=ok modifiers=ok "
            "dual_shift=ok e0=ok text=preserved\n");
    return true;
}
