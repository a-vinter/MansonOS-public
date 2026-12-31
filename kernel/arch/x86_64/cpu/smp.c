#include <limine.h>
#include <manson/smp.h>
#include <manson/cpu.h>
#include <manson/config.h>
#include <manson/interrupt.h>
#include <manson/apic.h>
#include <manson/heap.h>
#include <manson/sched.h>
#include <manson/log.h>
#include <manson/time.h>
#include <manson/io.h>
#include <manson/syscall.h>
#include <manson/vmm.h>

static struct limine_mp_info *cpu_info[MANSON_MAX_CPUS];
static _Atomic uint32_t online_count;

/* Limine guarantees that cpus[] contains the BSP, but does not assign it a
 * fixed array position.  Build the bounded internal ordering off to the side
 * so malformed topology cannot partially publish CPU state. */
static bool build_cpu_order(struct limine_mp_info *const *reported,
                            uint64_t reported_count, uint32_t bsp_lapic_id,
                            struct limine_mp_info **ordered, uint32_t capacity,
                            uint32_t *ordered_count) {
    if (!reported || !reported_count || !ordered || !capacity || !ordered_count)
        return false;

    struct limine_mp_info *bsp = NULL;
    for (uint64_t i = 0; i < reported_count; i++) {
        struct limine_mp_info *info = reported[i];
        if (!info) return false;
        if (info->lapic_id != bsp_lapic_id) continue;
        if (bsp) return false;
        bsp = info;
    }
    if (!bsp) return false;

    uint32_t count = 1;
    ordered[0] = bsp;
    for (uint64_t i = 0; i < reported_count && count < capacity; i++) {
        struct limine_mp_info *info = reported[i];
        if (info == bsp) continue;
        for (uint32_t j = 0; j < count; j++)
            if (ordered[j]->lapic_id == info->lapic_id) return false;
        ordered[count++] = info;
    }
    *ordered_count = count;
    return true;
}

static NORETURN void ap_entry(struct limine_mp_info *info) {
    uint32_t id = (uint32_t)info->extra_argument;
    cpu_local_activate(id);
    atomic_fetch_or_explicit(&vmm_kernel_space()->active_cpus, BIT(id),
                             memory_order_acq_rel);
    gdt_load();
    syscall_init_cpu();
    idt_load();
    if (!apic_init_local()) panic("APIC unavailable on AP%u", id);
    if (!timer_init_local()) panic("timer unavailable on AP%u", id);
    heap_init_cpu(id);
    sched_attach_bootstrap(true);
    cpu_local_publish_ready(id);
    KINFO("smp", "cpu%u lapic=%u ready", id, info->lapic_id);
    atomic_fetch_add_explicit(&online_count, 1, memory_order_release);
    sched_cpu_loop();
}

bool smp_prepare(struct limine_mp_response *response) {
    if (!response) return false;
    struct limine_mp_info *ordered[MANSON_MAX_CPUS];
    uint32_t count;
    if (!build_cpu_order(response->cpus, response->cpu_count,
                         response->bsp_lapic_id, ordered,
                         ARRAY_LEN(ordered), &count))
        return false;

    g_cpu_count = count;
    for (uint32_t id = 0; id < g_cpu_count; id++) {
        cpu_info[id] = ordered[id];
        cpu_local_prepare(id, ordered[id]->lapic_id);
        sched_prepare_cpu(id);
    }
    atomic_init(&online_count, 0);
    return true;
}

bool smp_start(void) {
    if (!cpu_is_ready(0)) return false;
    atomic_store_explicit(&online_count, 1, memory_order_release);
    for (uint32_t i = 1; i < g_cpu_count; i++) {
        cpu_info[i]->extra_argument = i;
        __atomic_store_n(&cpu_info[i]->goto_address, ap_entry, __ATOMIC_RELEASE);
    }
    uint64_t deadline = cycles() + time_tsc_hz() * 20;
    while (atomic_load_explicit(&online_count, memory_order_acquire) != g_cpu_count) {
        if (cycles() > deadline) return false;
        cpu_pause();
    }
    return true;
}

uint32_t smp_online_count(void) {
    return atomic_load_explicit(&online_count, memory_order_acquire);
}

bool smp_topology_selftest(void) {
    struct limine_mp_info ap0 = { .lapic_id = 11 };
    struct limine_mp_info ap1 = { .lapic_id = 19 };
    struct limine_mp_info bsp = { .lapic_id = 7 };
    struct limine_mp_info *bsp_last[] = { &ap0, &ap1, &bsp };
    struct {
        uint64_t before;
        struct limine_mp_info *slots[2];
        uint64_t after;
    } bounded = {
        .before = 0x4253504245464f52ULL,
        .after = 0x4253504146544552ULL,
    };
    uint32_t count = 0;
    struct limine_mp_info *singleton[] = { &bsp };
    struct limine_mp_info *single_result[1];
    bool singleton_ok = build_cpu_order(singleton, ARRAY_LEN(singleton), bsp.lapic_id,
                                        single_result, ARRAY_LEN(single_result), &count) &&
                        count == 1 && single_result[0] == &bsp;
    bool reordered = build_cpu_order(bsp_last, ARRAY_LEN(bsp_last), bsp.lapic_id,
                                     bounded.slots, ARRAY_LEN(bounded.slots), &count) &&
                     count == ARRAY_LEN(bounded.slots) &&
                     bounded.slots[0] == &bsp && bounded.slots[1] == &ap0 &&
                     bounded.before == 0x4253504245464f52ULL &&
                     bounded.after == 0x4253504146544552ULL;

    struct limine_mp_info duplicate_ap = { .lapic_id = ap0.lapic_id };
    struct limine_mp_info *duplicate[] = { &bsp, &ap0, &duplicate_ap };
    struct limine_mp_info *missing[] = { &ap0, &ap1 };
    struct limine_mp_info *with_null[] = { &bsp, NULL };
    struct limine_mp_info *scratch[3];
    bool malformed_rejected =
        !build_cpu_order(duplicate, ARRAY_LEN(duplicate), bsp.lapic_id,
                         scratch, ARRAY_LEN(scratch), &count) &&
        !build_cpu_order(missing, ARRAY_LEN(missing), bsp.lapic_id,
                         scratch, ARRAY_LEN(scratch), &count) &&
        !build_cpu_order(with_null, ARRAY_LEN(with_null), bsp.lapic_id,
                         scratch, ARRAY_LEN(scratch), &count);

    if (singleton_ok && reordered && malformed_rejected)
        KINFO("test", "SMP topology singleton=ok bsp_last=ok bounded=ok "
                      "malformed=rejected");
    return singleton_ok && reordered && malformed_rejected;
}
