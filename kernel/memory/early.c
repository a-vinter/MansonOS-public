#include <manson/early.h>
#include <manson/string.h>
#include <manson/compiler.h>

static uint8_t arena[64 * KiB] ALIGNED(CACHE_LINE);
static size_t offset;

void early_alloc_init(void) { offset = 0; memset(arena, 0, sizeof(arena)); }

void *early_alloc(size_t size, size_t alignment) {
    size_t start = ALIGN_UP(offset, alignment);
    if (start + size > sizeof(arena)) return NULL;
    offset = start + size;
    return &arena[start];
}

size_t early_alloc_used(void) { return offset; }
