#ifndef MANSON_TIME_H
#define MANSON_TIME_H

#include <manson/types.h>

#define TIME_TSC_SYNC_VECTOR 243

bool time_init(uint64_t tsc_hz);
bool time_sync_smp_tsc(void);
bool time_tsc_synchronized(void);
uint64_t time_tsc_max_error_ns(void);
uint64_t time_tsc_max_rtt_ns(void);
void time_tsc_sync_interrupt(void);
uint64_t cycles(void);
uint64_t cycles_begin(void);
uint64_t cycles_end(void);
uint64_t cycles_to_ns(uint64_t ticks);
uint64_t time_ns_to_ticks_ceil(uint64_t ns, uint64_t hz);
uint64_t monotonic_ns(void);
uint64_t time_tsc_hz(void);
bool timer_init_local(void);
void timer_arm_ns(uint64_t delta_ns);
void timer_disarm(void);
void timer_interrupt(void);
const char *timer_mode_name(void);

#endif
