#ifndef MANSON_CONSOLE_H
#define MANSON_CONSOLE_H

#include <manson/types.h>

void console_input_push(char c);
bool console_input_getc_nonblock(char *out);
int64_t console_input_read(char *dst, size_t capacity);
void console_claim_userspace(void);
void console_release_userspace(void);
bool console_userspace_active(void);

#endif
