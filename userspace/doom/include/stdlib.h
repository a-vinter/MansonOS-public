#ifndef MANSON_DOOM_STDLIB_H
#define MANSON_DOOM_STDLIB_H

#include <stddef.h>

#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1

void *malloc(size_t size);
void *calloc(size_t count, size_t size);
void *realloc(void *pointer, size_t size);
void free(void *pointer);
int abs(int value);
int atoi(const char *text);
long strtol(const char *text, char **end, int base);
char *getenv(const char *name);
int system(const char *command);
void exit(int status) __attribute__((noreturn));

#endif
