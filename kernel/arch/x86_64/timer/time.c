#include <manson/time.h>
#include <manson/cpu.h>
#include <manson/io.h>
#include <manson/boot.h>
#include <manson/log.h>
#include <manson/apic.h>

static uint64_t tsc_frequency;
static uint64_t boot_cycles;
static _Atomic uint64_t tsc_sync_sample;
static _Atomic uint32_t tsc_sync_ack;
static bool tsc_sync_complete;
static uint64_t tsc_sync_max_error_ns;
static uint64_t tsc_sync_max_rtt_ns;

static uint64_t raw_cycles(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t raw_cycles_ordered(void) {
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) : : "memory");
    return ((uint64_t)hi << 32) | lo;
}

static uint64_t apply_local_tsc_offset(uint64_t raw) {
    int64_t offset = atomic_load_explicit(&cpu_current()->tsc_offset_cycles,
                                          memory_order_relaxed);
    return raw + (uint64_t)offset;
}

static uint64_t pit_calibrate_tsc(void) {
    enum { PIT_HZ = 1193182, SAMPLE_HZ = 100, COUNT = PIT_HZ / SAMPLE_HZ };
    uint8_t saved = inb(0x61);
    outb(0x61, saved & (uint8_t)~3U);
    outb(0x43, 0xb0); /* channel 2, lobyte/hibyte, mode 0, binary */
    outb(0x42, COUNT & 0xff);
    outb(0x42, COUNT >> 8);
    uint64_t start = cycles();
    outb(0x61, (saved & (uint8_t)~2U) | 1U);
    uint64_t spins = 100000000ULL;
    while (!(inb(0x61) & BIT(5)) && --spins) cpu_pause();
    uint64_t elapsed = cycles() - start;
    outb(0x61, saved);
    return spins ? elapsed * SAMPLE_HZ : 0;
}

uint64_t cycles(void) { return raw_cycles(); }

uint64_t cycles_begin(void) { return raw_cycles_ordered(); }

uint64_t cycles_end(void) {
    uint32_t lo, hi;
    if (g_cpu_features.rdtscp) {
        uint32_t aux;
        __asm__ volatile("rdtscp; lfence"
                         : "=a"(lo), "=d"(hi), "=c"(aux) : : "memory");
    } else {
        /* x86-64 guarantees LFENCE.  Keep the benchmark API usable on CPUs
         * without RDTSCP instead of taking #UD in diagnostic code. */
        __asm__ volatile("lfence; rdtsc; lfence"
                         : "=a"(lo), "=d"(hi) : : "memory");
    }
    return ((uint64_t)hi << 32) | lo;
}

bool time_init(uint64_t hz) {
    if (!hz) {
        uint32_t a, b, c, d;
        cpuid(0, 0, &a, &b, &c, &d);
        if (a >= 0x15) {
            cpuid(0x15, 0, &a, &b, &c, &d);
            if (a && b && c) hz = (uint64_t)c * b / a;
        }
        if (!hz) {
            cpuid(0, 0, &a, &b, &c, &d);
            if (a >= 0x16) { cpuid(0x16, 0, &a, &b, &c, &d); hz = (uint64_t)a * 1000000ULL; }
        }
    }
    if (!hz) hz = pit_calibrate_tsc();
    if (!hz) return false;
    tsc_frequency = hz;
    boot_cycles = cycles();
    atomic_init(&tsc_sync_sample, 0);
    atomic_init(&tsc_sync_ack, 0);
    tsc_sync_complete = false;
    tsc_sync_max_error_ns = 0;
    tsc_sync_max_rtt_ns = 0;
    return true;
}

uint64_t time_tsc_hz(void) { return tsc_frequency; }
uint64_t cycles_to_ns(uint64_t ticks) {
    uint64_t whole = ticks / tsc_frequency;
    uint64_t rem = ticks % tsc_frequency;
    return whole * 1000000000ULL + rem * 1000000000ULL / tsc_frequency;
}

uint64_t time_ns_to_ticks_ceil(uint64_t ns, uint64_t hz) {
    if (!ns || !hz) return 0;

    /* Compute ceil(ns * hz / 1e9) without a 128-bit division helper.
     * Splitting both operands keeps the only fractional product below 1e18. */
    uint64_t seconds = ns / 1000000000ULL;
    uint64_t rem_ns = ns % 1000000000ULL;
    if (seconds && hz > UINT64_MAX / seconds) return UINT64_MAX;
    uint64_t ticks = seconds * hz;

    uint64_t whole_per_ns = hz / 1000000000ULL;
    uint64_t rem_hz = hz % 1000000000ULL;
    if (rem_ns && whole_per_ns > (UINT64_MAX - ticks) / rem_ns)
        return UINT64_MAX;
    ticks += rem_ns * whole_per_ns;

    uint64_t product = rem_ns * rem_hz;
    uint64_t fractional = product / 1000000000ULL;
    if (product % 1000000000ULL) fractional++;
    if (fractional > UINT64_MAX - ticks) return UINT64_MAX;
    return ticks + fractional;
}

static int64_t signed_cycle_delta(uint64_t lhs, uint64_t rhs) {
    if (lhs >= rhs) {
        uint64_t delta = lhs - rhs;
        return delta > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)delta;
    }
    uint64_t delta = rhs - lhs;
    return delta > (uint64_t)INT64_MAX ? INT64_MIN + 1 : -(int64_t)delta;
}

static uint64_t abs_cycle_delta(uint64_t lhs, uint64_t rhs) {
    return lhs >= rhs ? lhs - rhs : rhs - lhs;
}

void time_tsc_sync_interrupt(void) {
    uint64_t sample = raw_cycles_ordered();
    atomic_store_explicit(&tsc_sync_sample, sample, memory_order_relaxed);
    atomic_store_explicit(&tsc_sync_ack, cpu_id() + 1U, memory_order_release);
}

static bool tsc_probe_cpu(uint32_t cpu, uint64_t *remote_sample,
                          uint64_t *start, uint64_t *end) {
    if (cpu == 0 || cpu >= g_cpu_count || !remote_sample || !start || !end)
        return false;

    atomic_store_explicit(&tsc_sync_ack, 0, memory_order_relaxed);
    uint64_t before = raw_cycles_ordered();
    apic_send_ipi(g_cpus[cpu].lapic_id, TIME_TSC_SYNC_VECTOR);

    uint64_t timeout = time_ns_to_ticks_ceil(500000000ULL, tsc_frequency);
    while (atomic_load_explicit(&tsc_sync_ack, memory_order_acquire) != cpu + 1U) {
        if (raw_cycles() - before > timeout) return false;
        cpu_pause();
    }
    uint64_t after = raw_cycles_ordered();
    *remote_sample = atomic_load_explicit(&tsc_sync_sample, memory_order_relaxed);
    *start = before;
    *end = after;
    return true;
}

bool time_sync_smp_tsc(void) {
    enum { CALIBRATION_SAMPLES = 16, VERIFY_SAMPLES = 8 };
    if (cpu_id() != 0 || !tsc_frequency) return false;

    atomic_store_explicit(&g_cpus[0].tsc_offset_cycles, 0, memory_order_relaxed);
    tsc_sync_complete = false;
    tsc_sync_max_error_ns = 0;
    tsc_sync_max_rtt_ns = 0;

    for (uint32_t cpu = 1; cpu < g_cpu_count; cpu++) {
        if (!cpu_is_ready(cpu)) return false;

        uint64_t best_rtt = UINT64_MAX;
        int64_t best_offset = 0;
        for (uint32_t sample = 0; sample < CALIBRATION_SAMPLES; sample++) {
            uint64_t remote, start, end;
            if (!tsc_probe_cpu(cpu, &remote, &start, &end)) return false;
            uint64_t rtt = end - start;
            if (rtt >= best_rtt) continue;
            uint64_t midpoint = start + rtt / 2;
            best_rtt = rtt;
            best_offset = signed_cycle_delta(midpoint, remote);
        }
        if (best_rtt == UINT64_MAX) return false;
        atomic_store_explicit(&g_cpus[cpu].tsc_offset_cycles, best_offset,
                              memory_order_release);

        uint64_t verify_rtt = UINT64_MAX;
        uint64_t verify_error = UINT64_MAX;
        for (uint32_t sample = 0; sample < VERIFY_SAMPLES; sample++) {
            uint64_t remote, start, end;
            if (!tsc_probe_cpu(cpu, &remote, &start, &end)) return false;
            uint64_t rtt = end - start;
            if (rtt >= verify_rtt) continue;
            uint64_t midpoint = start + rtt / 2;
            uint64_t corrected = remote + (uint64_t)best_offset;
            verify_rtt = rtt;
            verify_error = abs_cycle_delta(midpoint, corrected);
        }
        if (verify_rtt == UINT64_MAX || verify_error == UINT64_MAX) return false;

        /* Midpoint synchronization cannot distinguish true TSC skew from
         * one-way IPI asymmetry.  Permit half of the best observed round trip
         * plus 100 us measurement slack; anything worse is unsafe to treat as
         * one cross-CPU clock domain. */
        uint64_t slack = time_ns_to_ticks_ceil(100000ULL, tsc_frequency);
        uint64_t tolerance = verify_rtt / 2;
        if (tolerance > UINT64_MAX - slack) tolerance = UINT64_MAX;
        else tolerance += slack;
        if (verify_error > tolerance) return false;

        uint64_t error_ns = cycles_to_ns(verify_error);
        uint64_t rtt_ns = cycles_to_ns(verify_rtt);
        if (error_ns > tsc_sync_max_error_ns) tsc_sync_max_error_ns = error_ns;
        if (rtt_ns > tsc_sync_max_rtt_ns) tsc_sync_max_rtt_ns = rtt_ns;
    }

    tsc_sync_complete = true;
    return true;
}

bool time_tsc_synchronized(void) { return tsc_sync_complete; }
uint64_t time_tsc_max_error_ns(void) { return tsc_sync_max_error_ns; }
uint64_t time_tsc_max_rtt_ns(void) { return tsc_sync_max_rtt_ns; }

uint64_t monotonic_ns(void) {
    uint64_t normalized = apply_local_tsc_offset(raw_cycles());
    return cycles_to_ns(normalized - boot_cycles);
}

bool timer_init_local(void) {
    struct timer_local *timer = &cpu_current()->timer;
    if (g_cpu_features.tsc_deadline) {
        timer->deadline_mode = true;
        apic_write_reg(0x320, 0x20U | (2U << 17));
        return true;
    }

    timer->deadline_mode = false;
    apic_write_reg(0x3e0, 0x3);
    apic_write_reg(0x320, 0x20U | BIT(16));
    apic_write_reg(0x380, UINT32_MAX);
    uint64_t start = raw_cycles();
    uint64_t end = start + tsc_frequency / 100;
    while (raw_cycles() < end) cpu_pause();
    uint32_t current = apic_read_reg(0x390);
    timer->lapic_frequency = (uint64_t)(UINT32_MAX - current) * 100;
    apic_write_reg(0x320, 0x20U);
    if (!timer->lapic_frequency) return false;
    return true;
}

void timer_arm_ns(uint64_t delta_ns) {
    struct timer_local *timer = &cpu_current()->timer;
    if (timer->deadline_mode) {
        uint64_t delta = time_ns_to_ticks_ceil(delta_ns, tsc_frequency);
        if (!delta) delta = 1;
        /* IA32_TSC_DEADLINE is compared against this CPU's raw hardware TSC;
         * never add the software cross-CPU normalization offset here. */
        uint64_t now = raw_cycles();
        uint64_t deadline = delta > UINT64_MAX - now ? UINT64_MAX : now + delta;
        wrmsr(0x6e0, deadline);
    } else {
        uint64_t count = time_ns_to_ticks_ceil(delta_ns, timer->lapic_frequency);
        if (!count) count = 1;
        if (count > UINT32_MAX) count = UINT32_MAX;
        apic_write_reg(0x380, (uint32_t)count);
    }
}

void timer_disarm(void) {
    struct timer_local *timer = &cpu_current()->timer;
    if (timer->deadline_mode)
        wrmsr(0x6e0, 0);
    else
        apic_write_reg(0x380, 0);
}

const char *timer_mode_name(void) {
    return cpu_current()->timer.deadline_mode ? "TSC-DEADLINE" : "LAPIC-ONESHOT";
}

void timer_interrupt(void) {
    struct cpu_local *cpu = cpu_current();
    cpu->stats.timer_events++;
}
