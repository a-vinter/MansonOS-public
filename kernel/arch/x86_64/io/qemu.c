#include <manson/qemu.h>
#include <manson/io.h>

NORETURN void qemu_exit(uint8_t code) {
    irq_disable();
    outl(0xf4, code);
    for (;;) cpu_halt();
}

NORETURN void reboot(void) {
    irq_disable();
    while (inb(0x64) & 2) cpu_pause();
    outb(0x64, 0xfe);
    for (;;) cpu_halt();
}
