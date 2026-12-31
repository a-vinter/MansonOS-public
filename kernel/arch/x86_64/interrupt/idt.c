#include <manson/interrupt.h>
#include <manson/types.h>
#include <manson/io.h>
#include <manson/cpu.h>
#include <manson/apic.h>
#include <manson/time.h>
#include <manson/print.h>
#include <manson/qemu.h>
#include <manson/serial.h>
#include <manson/sched.h>
#include <manson/process.h>
#include <manson/vmm.h>
#include <manson/spinlock.h>

struct idt_entry {
    uint16_t offset_lo, selector;
    uint8_t ist, attributes;
    uint16_t offset_mid;
    uint32_t offset_hi, zero;
} PACKED;
struct idtr { uint16_t limit; uint64_t base; } PACKED;

#define DECL_ISR(n) extern void isr##n(void)
DECL_ISR(0); DECL_ISR(1); DECL_ISR(2); DECL_ISR(3); DECL_ISR(4); DECL_ISR(5);
DECL_ISR(6); DECL_ISR(7); DECL_ISR(8); DECL_ISR(9); DECL_ISR(10); DECL_ISR(11);
DECL_ISR(12); DECL_ISR(13); DECL_ISR(14); DECL_ISR(15); DECL_ISR(16); DECL_ISR(17);
DECL_ISR(18); DECL_ISR(19); DECL_ISR(20); DECL_ISR(21); DECL_ISR(22); DECL_ISR(23);
DECL_ISR(24); DECL_ISR(25); DECL_ISR(26); DECL_ISR(27); DECL_ISR(28); DECL_ISR(29);
DECL_ISR(30); DECL_ISR(31); DECL_ISR(32); DECL_ISR(33); DECL_ISR(36); DECL_ISR(44);
DECL_ISR(240);
DECL_ISR(241); DECL_ISR(242); DECL_ISR(243); DECL_ISR(254); DECL_ISR(255); extern void isr_default(void);
extern void (*const dynamic_isr_stubs[MANSON_DYNAMIC_IRQ_COUNT])(void);

#define IRQ_SLOT_ACTIVE BIT(63)
#define IRQ_SLOT_INFLIGHT_MASK UINT32_MAX

struct irq_slot {
    _Atomic uint64_t state;
    irq_handler_t handler;
    void *context;
    uint32_t generation;
    uint8_t padding[CACHE_LINE - 28];
};

static struct irq_slot irq_slots[MANSON_DYNAMIC_IRQ_COUNT] ALIGNED(CACHE_LINE);
static spinlock_t irq_registry_lock = SPINLOCK_INIT;
static_assert(sizeof(struct irq_slot) == CACHE_LINE);

static void (*const exception_stubs[32])(void) = {
    isr0,isr1,isr2,isr3,isr4,isr5,isr6,isr7,isr8,isr9,isr10,isr11,isr12,isr13,isr14,isr15,
    isr16,isr17,isr18,isr19,isr20,isr21,isr22,isr23,isr24,isr25,isr26,isr27,isr28,isr29,isr30,isr31
};
static struct idt_entry idt[256] ALIGNED(16);
static struct idtr idtr = { sizeof(idt) - 1, (uintptr_t)idt };

static void set_gate(uint8_t vector, void (*handler)(void), uint8_t ist) {
    uintptr_t addr = (uintptr_t)handler;
    idt[vector] = (struct idt_entry) {
        .offset_lo = addr & 0xffff, .selector = 0x08, .ist = ist,
        .attributes = 0x8e, .offset_mid = (addr >> 16) & 0xffff,
        .offset_hi = (uint32_t)(addr >> 32), .zero = 0,
    };
}

void idt_init(void) {
    for (size_t i = 0; i < ARRAY_LEN(idt); i++) set_gate((uint8_t)i, isr_default, 0);
    for (size_t i = 0; i < ARRAY_LEN(exception_stubs); i++)
        set_gate((uint8_t)i, exception_stubs[i], 0);
    set_gate(2, isr2, MANSON_IST_NMI);
    set_gate(8, isr8, MANSON_IST_DOUBLE_FAULT);
    set_gate(18, isr18, MANSON_IST_MACHINE_CHECK);
    set_gate(32, isr32, 0); set_gate(33, isr33, 0); set_gate(36, isr36, 0);
    set_gate(44, isr44, 0);
    for (size_t i = 0; i < MANSON_DYNAMIC_IRQ_COUNT; i++)
        set_gate((uint8_t)(MANSON_DYNAMIC_IRQ_FIRST + i), dynamic_isr_stubs[i], 0);
    set_gate(240, isr240, 0); set_gate(241, isr241, 0);
    set_gate(VMM_TLB_SHOOTDOWN_VECTOR, isr242, 0);
    set_gate(TIME_TSC_SYNC_VECTOR, isr243, 0);
    /* DPL0-only synthetic entry used to exercise IST + paranoid SWAPGS. */
    set_gate(254, isr254, MANSON_IST_NMI);
    set_gate(255, isr255, 0);
    idt_load();
}

bool irq_register(irq_handler_t handler, void *context,
                  struct irq_registration *registration) {
    if (!handler || !registration || registration->active) return false;
    uint64_t flags = spin_lock_irqsave(&irq_registry_lock);
    bool ok = false;
    for (uint32_t i = 0; i < MANSON_DYNAMIC_IRQ_COUNT; i++) {
        struct irq_slot *slot = &irq_slots[i];
        if (atomic_load_explicit(&slot->state, memory_order_acquire) != 0)
            continue;
        uint32_t generation = ++slot->generation;
        if (!generation) generation = ++slot->generation;
        slot->handler = handler;
        slot->context = context;
        atomic_store_explicit(&slot->state, IRQ_SLOT_ACTIVE,
                              memory_order_release);
        *registration = (struct irq_registration) {
            .generation = generation,
            .vector = (uint8_t)(MANSON_DYNAMIC_IRQ_FIRST + i),
            .active = true,
        };
        ok = true;
        break;
    }
    spin_unlock_irqrestore(&irq_registry_lock, flags);
    return ok;
}

bool irq_unregister(struct irq_registration *registration) {
    if (!registration || !registration->active ||
        registration->vector < MANSON_DYNAMIC_IRQ_FIRST ||
        registration->vector >= MANSON_DYNAMIC_IRQ_FIRST + MANSON_DYNAMIC_IRQ_COUNT)
        return false;
    uint32_t index = registration->vector - MANSON_DYNAMIC_IRQ_FIRST;
    uint64_t flags = spin_lock_irqsave(&irq_registry_lock);
    struct irq_slot *slot = &irq_slots[index];
    uint64_t state = atomic_load_explicit(&slot->state, memory_order_acquire);
    if (!(state & IRQ_SLOT_ACTIVE) || slot->generation != registration->generation) {
        spin_unlock_irqrestore(&irq_registry_lock, flags);
        return false;
    }

    atomic_fetch_and_explicit(&slot->state, ~IRQ_SLOT_ACTIVE,
                              memory_order_acq_rel);
    while (atomic_load_explicit(&slot->state, memory_order_acquire) &
           IRQ_SLOT_INFLIGHT_MASK)
        cpu_pause();
    slot->handler = NULL;
    slot->context = NULL;
    registration->active = false;
    spin_unlock_irqrestore(&irq_registry_lock, flags);
    return true;
}

static bool irq_dispatch_dynamic(uint8_t vector) {
    uint32_t index = vector - MANSON_DYNAMIC_IRQ_FIRST;
    struct irq_slot *slot = &irq_slots[index];
    uint64_t state = atomic_load_explicit(&slot->state, memory_order_acquire);
    for (;;) {
        if (!(state & IRQ_SLOT_ACTIVE)) return false;
        if ((state & IRQ_SLOT_INFLIGHT_MASK) == IRQ_SLOT_INFLIGHT_MASK)
            panic("IRQ vector %u in-flight overflow", vector);
        if (atomic_compare_exchange_weak_explicit(
                &slot->state, &state, state + 1U, memory_order_acquire,
                memory_order_relaxed))
            break;
    }
    irq_handler_t handler = slot->handler;
    void *context = slot->context;
    handler(context);
    atomic_fetch_sub_explicit(&slot->state, 1U, memory_order_release);
    return true;
}

static _Atomic uint32_t irq_selftest_hits;

static void irq_selftest_handler(void *context) {
    _Atomic uint32_t *hits = context;
    atomic_fetch_add_explicit(hits, 1, memory_order_relaxed);
}

bool irq_registration_selftest(void) {
    struct irq_registration registration = {0};
    atomic_store_explicit(&irq_selftest_hits, 0, memory_order_relaxed);
    if (!irq_register(irq_selftest_handler, &irq_selftest_hits, &registration) ||
        registration.vector != MANSON_DYNAMIC_IRQ_FIRST)
        return false;
    __asm__ volatile("int $64" ::: "memory");
    bool ok = atomic_load_explicit(&irq_selftest_hits, memory_order_relaxed) == 1 &&
              irq_unregister(&registration) && !irq_unregister(&registration);
    __asm__ volatile("int $64" ::: "memory");
    return ok &&
           atomic_load_explicit(&irq_selftest_hits, memory_order_relaxed) == 1;
}

void idt_load(void) { __asm__ volatile("lidt %0" : : "m"(idtr)); }

static bool vector_uses_ist(uint64_t vector) {
    return vector == 2 || vector == 8 || vector == 18 || vector == 254;
}

static void dump_fault(struct interrupt_frame *f) {
    uint64_t interrupted_rsp = ((f->cs & 3) || vector_uses_ist(f->vector))
        ? ((const uint64_t *)f)[20]
        : (uintptr_t)f + sizeof(*f);
    kprintf("\nFAULT cpu=%u vector=%llu error=%llx rip=%llx cs=%llx rsp=%llx rflags=%llx cr2=%llx\n",
            cpu_id(), (unsigned long long)f->vector, (unsigned long long)f->error,
            (unsigned long long)f->rip, (unsigned long long)f->cs,
            (unsigned long long)interrupted_rsp,
            (unsigned long long)f->rflags, (unsigned long long)read_cr2());
    kprintf(" rax=%016llx rbx=%016llx rcx=%016llx rdx=%016llx\n",
            (unsigned long long)f->rax, (unsigned long long)f->rbx,
            (unsigned long long)f->rcx, (unsigned long long)f->rdx);
    kprintf(" rsi=%016llx rdi=%016llx rbp=%016llx\n",
            (unsigned long long)f->rsi, (unsigned long long)f->rdi,
            (unsigned long long)f->rbp);
    kprintf(" r8 =%016llx r9 =%016llx r10=%016llx r11=%016llx\n",
            (unsigned long long)f->r8, (unsigned long long)f->r9,
            (unsigned long long)f->r10, (unsigned long long)f->r11);
    kprintf(" r12=%016llx r13=%016llx r14=%016llx r15=%016llx\n",
            (unsigned long long)f->r12, (unsigned long long)f->r13,
            (unsigned long long)f->r14, (unsigned long long)f->r15);
}


static bool user_process_exception(uint64_t vector) {
    /* NMI, double fault, and machine check are system-level fatal events. */
    return vector < 32 && vector != 2 && vector != 8 && vector != 18;
}

static NORETURN void terminate_user_exception(struct interrupt_frame *frame) {
    struct process_fault fault = {
        .vector = frame->vector,
        .error = frame->error,
        .rip = frame->rip,
        .address = frame->vector == 14 ? read_cr2() : 0,
        .address_valid = frame->vector == 14,
    };
    sched_fault_current(&fault);
}

static bool ist_probe_seen;

bool interrupt_ist_selftest(void) {
    uint64_t flags, kernel_gs = rdmsr(0xc0000101U);
    if ((int64_t)kernel_gs >= 0) return false;

    __asm__ volatile("pushfq; popq %0; cli" : "=r"(flags) :: "memory");
    ist_probe_seen = false;
    /* Simulate the SYSCALL hazard window: CPL0 CS with user GS still active. */
    __asm__ volatile("swapgs; int $254; swapgs" ::: "memory");
    bool ok = ist_probe_seen && rdmsr(0xc0000101U) == kernel_gs;
    if (flags & BIT(9)) irq_enable();
    return ok;
}

void interrupt_dispatch(struct interrupt_frame *frame) {
    cpu_current()->stats.interrupts++;
    if (frame->vector >= MANSON_DYNAMIC_IRQ_FIRST &&
        frame->vector < MANSON_DYNAMIC_IRQ_FIRST + MANSON_DYNAMIC_IRQ_COUNT) {
        irq_dispatch_dynamic((uint8_t)frame->vector);
        apic_eoi();
        return;
    }
    switch (frame->vector) {
        case 32:
            timer_interrupt();
            apic_eoi();
            sched_timer_interrupt((frame->cs & 3) == 3);
            return;
        case 33: keyboard_irq(); outb(0x20, 0x20); apic_eoi(); return;
        case 36: serial_irq(); outb(0x20, 0x20); apic_eoi(); return;
        case 44: mouse_irq(); apic_eoi(); return;
        case 240: apic_eoi(); return;
        case 241: irq_disable(); for (;;) cpu_halt();
        case VMM_TLB_SHOOTDOWN_VECTOR:
            vmm_tlb_shootdown_interrupt(); apic_eoi(); return;
        case TIME_TSC_SYNC_VECTOR:
            time_tsc_sync_interrupt(); apic_eoi(); return;
        case 254:
            /* Reaching C proves paranoid entry repaired kernel GS. */
            ist_probe_seen = gdt_ist_contains(MANSON_IST_NMI, (uintptr_t)frame);
            return;
        case 255: return;
        default:
            if (frame->vector < 32) {
                if ((frame->cs & 3) == 3 && user_process_exception(frame->vector))
                    terminate_user_exception(frame);
                dump_fault(frame);
                panic("unhandled CPU exception");
            }
            apic_eoi();
    }
}

NORETURN void panic(const char *fmt, ...) {
    irq_disable();
    uint64_t irq_flags = print_record_begin();
    kprintf_record("\n[%06llu.%06llu] [cpu%u] PANIC kernel: ",
                   (unsigned long long)(monotonic_ns() / 1000000000ULL),
                   (unsigned long long)((monotonic_ns() / 1000ULL) % 1000000ULL),
                   cpu_id());
    va_list ap; va_start(ap, fmt); kvprintf_record(fmt, ap); va_end(ap);
    kprintf_record("\n");
    print_record_end(irq_flags);
    apic_broadcast_ipi(241, false);
    qemu_exit(0x11);
}
