#include <manson/interrupt.h>
#include <manson/io.h>
#include <manson/input.h>
#include <manson/print.h>
#include <manson/time.h>

#define I8042_DATA 0x60U
#define I8042_STATUS 0x64U
#define I8042_COMMAND 0x64U

#define I8042_STATUS_OUTPUT_FULL BIT(0)
#define I8042_STATUS_INPUT_FULL BIT(1)
#define I8042_STATUS_AUX_DATA BIT(5)

#define I8042_CMD_READ_CONFIG 0x20U
#define I8042_CMD_WRITE_CONFIG 0x60U
#define I8042_CMD_ENABLE_AUX 0xa8U
#define I8042_CMD_WRITE_AUX 0xd4U

#define I8042_CONFIG_AUX_IRQ BIT(1)
#define I8042_CONFIG_AUX_DISABLE BIT(5)

#define PS2_CMD_SET_DEFAULTS 0xf6U
#define PS2_CMD_ENABLE_REPORTING 0xf4U
#define PS2_ACK 0xfaU
#define PS2_RESEND 0xfeU

#define PS2_IO_TIMEOUT_NS UINT64_C(20000000)
#define PS2_COMMAND_RETRIES 3U

struct ps2_mouse_packet {
    int32_t x;
    int32_t y;
    uint8_t buttons;
    bool overflow;
};

struct ps2_mouse_state {
    uint8_t bytes[3];
    uint8_t index;
    uint8_t buttons;
};

static struct ps2_mouse_state mouse_state;

static bool wait_input_empty(void) {
    uint64_t deadline = monotonic_ns() + PS2_IO_TIMEOUT_NS;
    while (inb(I8042_STATUS) & I8042_STATUS_INPUT_FULL) {
        if (monotonic_ns() >= deadline) return false;
        cpu_pause();
    }
    return true;
}

static bool read_output(uint8_t *value, bool aux_only) {
    if (!value) return false;
    uint64_t deadline = monotonic_ns() + PS2_IO_TIMEOUT_NS;
    while (monotonic_ns() < deadline) {
        uint8_t status = inb(I8042_STATUS);
        if (!(status & I8042_STATUS_OUTPUT_FULL)) {
            cpu_pause();
            continue;
        }
        uint8_t byte = inb(I8042_DATA);
        if (!aux_only || (status & I8042_STATUS_AUX_DATA)) {
            *value = byte;
            return true;
        }
    }
    return false;
}

static bool controller_command(uint8_t command) {
    if (!wait_input_empty()) return false;
    outb(I8042_COMMAND, command);
    return true;
}

static bool controller_data(uint8_t value) {
    if (!wait_input_empty()) return false;
    outb(I8042_DATA, value);
    return true;
}

static void drain_output(void) {
    for (uint32_t i = 0; i < 32U; i++) {
        if (!(inb(I8042_STATUS) & I8042_STATUS_OUTPUT_FULL)) return;
        (void)inb(I8042_DATA);
    }
}

static bool mouse_command(uint8_t command) {
    for (uint32_t attempt = 0; attempt < PS2_COMMAND_RETRIES; attempt++) {
        uint8_t response;
        if (!controller_command(I8042_CMD_WRITE_AUX) ||
            !controller_data(command) || !read_output(&response, true))
            return false;
        if (response == PS2_ACK) return true;
        if (response != PS2_RESEND) return false;
    }
    return false;
}

bool ps2_mouse_init(void) {
    mouse_state = (struct ps2_mouse_state){0};
    drain_output();

    if (!controller_command(I8042_CMD_ENABLE_AUX) ||
        !controller_command(I8042_CMD_READ_CONFIG))
        return false;

    uint8_t config;
    if (!read_output(&config, false)) return false;
    config |= I8042_CONFIG_AUX_IRQ;
    config &= (uint8_t)~I8042_CONFIG_AUX_DISABLE;
    if (!controller_command(I8042_CMD_WRITE_CONFIG) ||
        !controller_data(config))
        return false;

    return mouse_command(PS2_CMD_SET_DEFAULTS) &&
           mouse_command(PS2_CMD_ENABLE_REPORTING);
}

static bool decode_byte(struct ps2_mouse_state *state, uint8_t byte,
                        struct ps2_mouse_packet *packet) {
    if (!state || !packet) return false;
    if (!state->index && !(byte & BIT(3))) return false;

    state->bytes[state->index++] = byte;
    if (state->index != 3U) return false;
    state->index = 0;

    uint8_t status = state->bytes[0];
    packet->x = (int32_t)state->bytes[1] -
                ((status & BIT(4)) ? 256 : 0);
    packet->y = (int32_t)state->bytes[2] -
                ((status & BIT(5)) ? 256 : 0);
    packet->buttons = status & 0x07U;
    packet->overflow = (state->bytes[0] & (BIT(6) | BIT(7))) != 0;
    return true;
}

static void publish_button(uint16_t code, bool pressed) {
    const struct input_event event = {
        .type = INPUT_EVENT_POINTER_BUTTON,
        .code = code,
        .state = pressed ? INPUT_SWITCH_PRESSED : INPUT_SWITCH_RELEASED,
    };
    (void)input_publish(&event);
}

static void publish_packet(struct ps2_mouse_state *state,
                           const struct ps2_mouse_packet *packet) {
    uint8_t changed = state->buttons ^ packet->buttons;
    if (changed & BIT(0))
        publish_button(INPUT_POINTER_BUTTON_LEFT,
                       (packet->buttons & BIT(0)) != 0);
    if (changed & BIT(1))
        publish_button(INPUT_POINTER_BUTTON_RIGHT,
                       (packet->buttons & BIT(1)) != 0);
    if (changed & BIT(2))
        publish_button(INPUT_POINTER_BUTTON_MIDDLE,
                       (packet->buttons & BIT(2)) != 0);
    state->buttons = packet->buttons;

    if (!packet->overflow && (packet->x || packet->y)) {
        const struct input_event event = {
            .type = INPUT_EVENT_POINTER_MOTION,
            .x = packet->x,
            .y = packet->y,
        };
        (void)input_publish(&event);
    }
}

void mouse_irq(void) {
    uint8_t status = inb(I8042_STATUS);
    if (!(status & I8042_STATUS_OUTPUT_FULL) ||
        !(status & I8042_STATUS_AUX_DATA))
        return;

    struct ps2_mouse_packet packet;
    if (decode_byte(&mouse_state, inb(I8042_DATA), &packet))
        publish_packet(&mouse_state, &packet);
}

bool ps2_mouse_selftest(void) {
    struct ps2_mouse_state state = {0};
    struct ps2_mouse_packet packet;

    if (decode_byte(&state, 0x00, &packet) || state.index != 0 ||
        decode_byte(&state, 0x28, &packet) ||
        decode_byte(&state, 0x05, &packet) ||
        !decode_byte(&state, 0xfd, &packet) ||
        packet.x != 5 || packet.y != -3 || packet.buttons != 0 ||
        packet.overflow)
        return false;

    if (decode_byte(&state, 0x28, &packet) ||
        decode_byte(&state, 0xc8, &packet) ||
        !decode_byte(&state, 0x38, &packet) ||
        packet.x != 200 || packet.y != -200 || packet.buttons != 0 ||
        packet.overflow)
        return false;

    if (decode_byte(&state, 0x09, &packet) ||
        decode_byte(&state, 0x00, &packet) ||
        !decode_byte(&state, 0x00, &packet) || packet.buttons != BIT(0))
        return false;

    if (decode_byte(&state, 0x48, &packet) ||
        decode_byte(&state, 0x7f, &packet) ||
        !decode_byte(&state, 0x7f, &packet) || !packet.overflow)
        return false;

    kprintf("TEST-DIAG input.ps2_mouse packet=3byte sync=ok motion=relative "
            "buttons=3 overflow=drop-motion\n");
    return true;
}
