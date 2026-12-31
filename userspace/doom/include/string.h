#ifndef MANSON_DOOM_STRING_H
#define MANSON_DOOM_STRING_H

#include <stddef.h>

void *memcpy(void *dst, const void *src, size_t length);
void *memmove(void *dst, const void *src, size_t length);
void *memset(void *dst, int value, size_t length);
int memcmp(const void *left, const void *right, size_t length);
size_t strlen(const char *text);
int strcmp(const char *left, const char *right);
int strncmp(const char *left, const char *right, size_t length);
char *strcpy(char *dst, const char *src);
char *strncpy(char *dst, const char *src, size_t length);
char *strcat(char *dst, const char *src);
char *strchr(const char *text, int value);
char *strrchr(const char *text, int value);
char *strstr(const char *haystack, const char *needle);
char *strdup(const char *text);

#endif
