#include <manson/cpu.h>
#include <manson/string.h>
#include <manson/log.h>
#include <manson/io.h>

struct cpu_features g_cpu_features;
struct cpu_local g_cpus[MANSON_MAX_CPUS] ALIGNED(CACHE_LINE);
uint32_t g_cpu_count;

void cpuid(uint32_t leaf, uint32_t subleaf, uint32_t *a, uint32_t *b,
           uint32_t *c, uint32_t *d) {
    __asm__ volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
                     : "a"(leaf), "c"(subleaf));
}

void cpu_detect_features(void) {
    uint32_t a, b, c, d;
    cpuid(0, 0, &a, &b, &c, &d);
    uint32_t max_basic = a;
    memcpy(&g_cpu_features.vendor[0], &b, 4);
    memcpy(&g_cpu_features.vendor[4], &d, 4);
    memcpy(&g_cpu_features.vendor[8], &c, 4);
    g_cpu_features.vendor[12] = '\0';
    cpuid(1, 0, &a, &b, &c, &d);
    uint32_t family = (a >> 8) & 0xf;
    uint32_t model = (a >> 4) & 0xf;
    if (family == 0xf) family += (a >> 20) & 0xff;
    if (family == 0x6 || family == 0xf) model |= ((a >> 16) & 0xf) << 4;
    g_cpu_features.family = family;
    g_cpu_features.model = model;
    g_cpu_features.stepping = a & 0xf;
    g_cpu_features.logical_cpus = (b >> 16) & 0xff;
    g_cpu_features.cache_line_bytes = ((b >> 8) & 0xff) * 8;
    g_cpu_features.apic = d & BIT(9);
    g_cpu_features.sse = d & BIT(25);
    g_cpu_features.sse2 = d & BIT(26);
    g_cpu_features.x2apic = c & BIT(21);
    g_cpu_features.tsc_deadline = c & BIT(24);
    g_cpu_features.xsave = c & BIT(26);
    g_cpu_features.avx = c & BIT(28);
    if (max_basic >= 4) {
        for (uint32_t i = 0; i < 32; i++) {
            cpuid(4, i, &a, &b, &c, &d);
            uint32_t type = a & 0x1f;
            if (!type) break;
            uint32_t level = (a >> 5) & 7;
            uint64_t bytes = (uint64_t)((b >> 22) + 1) *
                             (uint64_t)(((b >> 12) & 0x3ff) + 1) *
                             (uint64_t)((b & 0xfff) + 1) * (uint64_t)(c + 1);
            uint32_t kib = (uint32_t)(bytes / KiB);
            if (level == 1 && (type == 1 || type == 3)) g_cpu_features.l1d_kib = kib;
            else if (level == 2) g_cpu_features.l2_kib = kib;
            else if (level == 3) g_cpu_features.l3_kib = kib;
        }
    }
    cpuid(0x80000000, 0, &a, &b, &c, &d);
    uint32_t max_ext = a;
    if (max_ext >= 0x80000001) {
        cpuid(0x80000001, 0, &a, &b, &c, &d);
        g_cpu_features.rdtscp = d & BIT(27);
        g_cpu_features.page_1g = d & BIT(26);
        g_cpu_features.syscall = d & BIT(11);
    }
    if (max_ext >= 0x80000007) {
        cpuid(0x80000007, 0, &a, &b, &c, &d);
        g_cpu_features.invariant_tsc = d & BIT(8);
    }
    if (max_ext >= 0x80000005 && !g_cpu_features.l1d_kib) {
        cpuid(0x80000005, 0, &a, &b, &c, &d);
        g_cpu_features.l1d_kib = c >> 24;
    }
    if (max_ext >= 0x80000006) {
        cpuid(0x80000006, 0, &a, &b, &c, &d);
        if (!g_cpu_features.l2_kib) g_cpu_features.l2_kib = c >> 16;
        if (!g_cpu_features.l3_kib) g_cpu_features.l3_kib = ((d >> 18) & 0x3fff) * 512;
    }
}

void cpu_print_features(void) {
    KINFO("cpu", "vendor=%s family=%u model=%u stepping=%u logical=%u",
          g_cpu_features.vendor, g_cpu_features.family, g_cpu_features.model,
          g_cpu_features.stepping, g_cpu_count);
    KINFO("cpu", "apic=%u x2apic=%u invariant_tsc=%u rdtscp=%u deadline=%u",
          g_cpu_features.apic, g_cpu_features.x2apic, g_cpu_features.invariant_tsc,
          g_cpu_features.rdtscp, g_cpu_features.tsc_deadline);
    KINFO("cpu", "sse=%u sse2=%u avx=%u xsave=%u page1g=%u syscall=%u (SIMD disabled)",
          g_cpu_features.sse, g_cpu_features.sse2, g_cpu_features.avx,
          g_cpu_features.xsave, g_cpu_features.page_1g, g_cpu_features.syscall);
    KINFO("cpu", "cache line=%u L1d=%uKiB L2=%uKiB L3=%uKiB",
          g_cpu_features.cache_line_bytes, g_cpu_features.l1d_kib,
          g_cpu_features.l2_kib, g_cpu_features.l3_kib);
}

void cpu_local_prepare(uint32_t id, uint32_t lapic_id) {
    memset(&g_cpus[id], 0, sizeof(g_cpus[id]));
    g_cpus[id].self = &g_cpus[id];
    g_cpus[id].id = id;
    g_cpus[id].lapic_id = lapic_id;
    atomic_init(&g_cpus[id].runtime_state, CPU_RUNTIME_OFFLINE);
    atomic_init(&g_cpus[id].tsc_offset_cycles, 0);
}

void cpu_local_activate(uint32_t id) {
    /* User GS starts at zero; SWAPGS exchanges it with this kernel-local base. */
    wrmsr(0xc0000102U, 0);
    wrmsr(0xc0000101U, (uintptr_t)&g_cpus[id]);
    atomic_store_explicit(&g_cpus[id].runtime_state, CPU_RUNTIME_BOOTING,
                          memory_order_release);
}

void cpu_local_publish_ready(uint32_t id) {
    atomic_store_explicit(&g_cpus[id].runtime_state, CPU_RUNTIME_READY,
                          memory_order_release);
}

enum cpu_runtime_state cpu_runtime_state_load(uint32_t id) {
    if (id >= g_cpu_count) return CPU_RUNTIME_OFFLINE;
    return (enum cpu_runtime_state)atomic_load_explicit(
        &g_cpus[id].runtime_state, memory_order_acquire);
}

bool cpu_is_ready(uint32_t id) {
    return cpu_runtime_state_load(id) == CPU_RUNTIME_READY;
}

struct cpu_local *cpu_current(void) {
    struct cpu_local *cpu;
    __asm__ volatile("movq %%gs:0, %0" : "=r"(cpu));
    return cpu;
}

uint32_t cpu_id(void) { return cpu_current()->id; }
