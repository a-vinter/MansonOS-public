#ifndef MANSON_TYPES_H
#define MANSON_TYPES_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdatomic.h>

#define KiB (1024ULL)
#define MiB (1024ULL * KiB)
#define GiB (1024ULL * MiB)
#define PAGE_SIZE 4096ULL
#define CACHE_LINE 64ULL
#define ARRAY_LEN(x) (sizeof(x) / sizeof((x)[0]))
#define ALIGN_UP(v, a) (((v) + ((a) - 1)) & ~((a) - 1))
#define ALIGN_DOWN(v, a) ((v) & ~((a) - 1))
#define BIT(n) (1ULL << (n))

#endif
