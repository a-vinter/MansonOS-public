#ifndef MANSON_BENCH_H
#define MANSON_BENCH_H

#include <manson/types.h>

void bench_run(const char *which);
void bench_ring(void);
void bench_pmm(void);
void bench_heap(void);
void bench_switch(void);

#endif
