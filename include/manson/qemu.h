#ifndef MANSON_QEMU_H
#define MANSON_QEMU_H

#include <manson/types.h>
#include <manson/compiler.h>

NORETURN void qemu_exit(uint8_t code);
NORETURN void reboot(void);

#endif
