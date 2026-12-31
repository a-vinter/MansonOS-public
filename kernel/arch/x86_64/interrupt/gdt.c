#include <manson/interrupt.h>
#include <manson/cpu.h>
#include <manson/string.h>
#include <manson/config.h>

#define GDT_KERNEL_CODE 0x08
#define GDT_KERNEL_DATA 0x10
#define GDT_USER_DATA   0x18
#define GDT_USER_CODE   0x20
#define GDT_TSS         0x28
#define IST_STACK_SIZE  (2 * PAGE_SIZE)
#define IST_STACK_COUNT 3

struct gdtr { uint16_t limit; uint64_t base; } PACKED;

struct tss64 {
    uint32_t reserved0;
    uint64_t rsp0;
    uint64_t rsp1;
    uint64_t rsp2;
    uint64_t reserved1;
    uint64_t ist[7];
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t io_map_base;
} PACKED;

struct gdt_cpu {
    uint64_t entries[7];
    struct tss64 tss;
    bool ready;
} ALIGNED(CACHE_LINE);

static struct gdt_cpu cpu_gdts[MANSON_MAX_CPUS];
static uint8_t ist_stacks[MANSON_MAX_CPUS][IST_STACK_COUNT][IST_STACK_SIZE]
    ALIGNED(PAGE_SIZE);
extern void gdt_load_asm(const struct gdtr *gdtr);

static void set_tss_descriptor(struct gdt_cpu *state) {
    uintptr_t base = (uintptr_t)&state->tss;
    uint64_t limit = sizeof(state->tss) - 1;
    state->entries[GDT_TSS / 8] =
        (limit & 0xffff) |
        ((base & 0xffffff) << 16) |
        (0x89ULL << 40) |
        (((limit >> 16) & 0xf) << 48) |
        (((base >> 24) & 0xff) << 56);
    state->entries[GDT_TSS / 8 + 1] = base >> 32;
}

static struct gdt_cpu *prepare_current(void) {
    struct gdt_cpu *state = &cpu_gdts[cpu_id()];
    if (state->ready) return state;
    memset(state, 0, sizeof(*state));
    state->entries[GDT_KERNEL_CODE / 8] = 0x00af9a000000ffffULL;
    state->entries[GDT_KERNEL_DATA / 8] = 0x00cf92000000ffffULL;
    state->entries[GDT_USER_DATA / 8] = 0x00cff2000000ffffULL;
    state->entries[GDT_USER_CODE / 8] = 0x00affa000000ffffULL;
    state->tss.io_map_base = sizeof(state->tss);
    uint32_t cpu = cpu_id();
    state->tss.ist[MANSON_IST_NMI - 1] =
        (uintptr_t)&ist_stacks[cpu][MANSON_IST_NMI - 1][IST_STACK_SIZE];
    state->tss.ist[MANSON_IST_DOUBLE_FAULT - 1] =
        (uintptr_t)&ist_stacks[cpu][MANSON_IST_DOUBLE_FAULT - 1][IST_STACK_SIZE];
    state->tss.ist[MANSON_IST_MACHINE_CHECK - 1] =
        (uintptr_t)&ist_stacks[cpu][MANSON_IST_MACHINE_CHECK - 1][IST_STACK_SIZE];
    uintptr_t rsp;
    __asm__ volatile("mov %%rsp, %0" : "=r"(rsp));
    state->tss.rsp0 = rsp;
    set_tss_descriptor(state);
    state->ready = true;
    return state;
}

void gdt_init(void) { gdt_load(); }

void gdt_load(void) {
    struct gdt_cpu *state = prepare_current();
    const struct gdtr gdtr = {
        .limit = sizeof(state->entries) - 1,
        .base = (uintptr_t)state->entries,
    };
    gdt_load_asm(&gdtr);
}

void gdt_set_kernel_stack(uint64_t rsp0) {
    struct gdt_cpu *state = &cpu_gdts[cpu_id()];
    state->tss.rsp0 = rsp0;
}
bool gdt_ist_contains(uint8_t ist_index, uintptr_t address) {
    if (ist_index < 1 || ist_index > IST_STACK_COUNT) return false;
    uint32_t cpu = cpu_id();
    uintptr_t base = (uintptr_t)&ist_stacks[cpu][ist_index - 1][0];
    uintptr_t top = base + IST_STACK_SIZE;
    return address >= base && address < top;
}
