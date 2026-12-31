#ifndef MANSON_PRINT_H
#define MANSON_PRINT_H

#include <manson/types.h>
#include <manson/compiler.h>

void kvprintf(const char *fmt, va_list ap);
void kprintf(const char *fmt, ...) PRINTF_LIKE(1, 2);
void kserial_vprintf(const char *fmt, va_list ap);
void kserial_printf(const char *fmt, ...) PRINTF_LIKE(1, 2);
/*
 * Keep one logical output record contiguous across the serial/framebuffer
 * sinks.  The *_record functions are valid only between begin/end; ordinary
 * callers should continue to use kprintf(), kserial_printf(), or
 * console_write(), which acquire their own record boundary.
 */
uint64_t print_record_begin(void);
void print_record_end(uint64_t record_token);
void kvprintf_record(const char *fmt, va_list ap);
void kprintf_record(const char *fmt, ...) PRINTF_LIKE(1, 2);
void kserial_vprintf_record(const char *fmt, va_list ap);
void kserial_printf_record(const char *fmt, ...) PRINTF_LIKE(1, 2);
int ksnprintf(char *dst, size_t cap, const char *fmt, ...) PRINTF_LIKE(3, 4);
void console_write(const char *data, size_t length);

#endif
