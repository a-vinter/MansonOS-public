#ifndef MANSON_EARLY_H
#define MANSON_EARLY_H

#include <manson/types.h>

void early_alloc_init(void);
void *early_alloc(size_t size, size_t alignment);
size_t early_alloc_used(void);

#endif
