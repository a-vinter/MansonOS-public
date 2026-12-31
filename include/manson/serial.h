#ifndef MANSON_SERIAL_H
#define MANSON_SERIAL_H

#include <manson/types.h>

void serial_init(void);
void serial_putc(char c);
void serial_write(const char *s);
bool serial_getc_nonblock(char *out);
void serial_irq(void);

#endif
