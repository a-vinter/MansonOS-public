#include <manson/serial.h>
#include <manson/io.h>
#include <manson/console.h>

enum { COM1 = 0x3f8 };

void serial_init(void) {
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x80);
    outb(COM1 + 0, 0x01);
    outb(COM1 + 1, 0x00);
    outb(COM1 + 3, 0x03);
    outb(COM1 + 2, 0xc7);
    outb(COM1 + 4, 0x0b);
    outb(COM1 + 1, 0x01);
}

void serial_putc(char c) {
    if (c == '\n') serial_putc('\r');
    while ((inb(COM1 + 5) & 0x20) == 0) cpu_pause();
    outb(COM1, (uint8_t)c);
}

void serial_write(const char *s) {
    while (*s) serial_putc(*s++);
}

bool serial_getc_nonblock(char *out) {
    return console_input_getc_nonblock(out);
}

void serial_irq(void) {
    while (inb(COM1 + 5) & 1)
        console_input_push((char)inb(COM1));
}
