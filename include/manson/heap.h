#ifndef MANSON_HEAP_H
#define MANSON_HEAP_H

#include <manson/types.h>

void heap_init_cpu(uint32_t cpu);
void *kalloc(size_t size);
void kfree(void *ptr);
bool heap_selftest(void);
void heap_print_stats(void);

#endif
