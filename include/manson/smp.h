#ifndef MANSON_SMP_H
#define MANSON_SMP_H

#include <manson/types.h>
struct limine_mp_response;

bool smp_prepare(struct limine_mp_response *response);
bool smp_start(void);
uint32_t smp_online_count(void);
bool smp_topology_selftest(void);

#endif
