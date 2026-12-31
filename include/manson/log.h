#ifndef MANSON_LOG_H
#define MANSON_LOG_H

#include <manson/types.h>
#include <manson/compiler.h>

enum log_level { LOG_TRACE, LOG_DEBUG, LOG_INFO, LOG_WARN, LOG_ERROR, LOG_PANIC };
void log_emit(enum log_level level, const char *component, const char *fmt, ...)
    PRINTF_LIKE(3, 4);

#define KTRACE(c, ...) log_emit(LOG_TRACE, c, __VA_ARGS__)
#define KDEBUG(c, ...) log_emit(LOG_DEBUG, c, __VA_ARGS__)
#define KINFO(c, ...)  log_emit(LOG_INFO,  c, __VA_ARGS__)
#define KWARN(c, ...)  log_emit(LOG_WARN,  c, __VA_ARGS__)
#define KERROR(c, ...) log_emit(LOG_ERROR, c, __VA_ARGS__)

#endif
