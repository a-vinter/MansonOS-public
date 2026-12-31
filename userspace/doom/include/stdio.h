#ifndef MANSON_DOOM_STDIO_H
#define MANSON_DOOM_STDIO_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

typedef struct manson_file FILE;
typedef int64_t off_t;

extern FILE *stdin;
extern FILE *stdout;
extern FILE *stderr;

#define EOF (-1)
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2

FILE *fopen(const char *path, const char *mode);
int fclose(FILE *stream);
size_t fread(void *ptr, size_t size, size_t count, FILE *stream);
size_t fwrite(const void *ptr, size_t size, size_t count, FILE *stream);
int fseek(FILE *stream, long offset, int whence);
long ftell(FILE *stream);
int fflush(FILE *stream);
int putc(int value, FILE *stream);
int putchar(int value);
int puts(const char *text);
int printf(const char *format, ...);
int fprintf(FILE *stream, const char *format, ...);
int snprintf(char *dst, size_t capacity, const char *format, ...);
int vsnprintf(char *dst, size_t capacity, const char *format, va_list args);
int vfprintf(FILE *stream, const char *format, va_list args);
int sscanf(const char *text, const char *format, ...);
int remove(const char *path);
int rename(const char *old_path, const char *new_path);

#endif
