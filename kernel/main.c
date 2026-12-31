#include <manson/boot.h>
#include <manson/serial.h>
#include <manson/framebuffer.h>
#include <manson/print.h>
#include <manson/log.h>
#include <manson/cpu.h>
#include <manson/smp.h>
#include <manson/time.h>
#include <manson/interrupt.h>
#include <manson/apic.h>
#include <manson/early.h>
#include <manson/pmm.h>
#include <manson/vmm.h>
#include <manson/heap.h>
#include <manson/sched.h>
#include <manson/pci.h>
#include <manson/selftest.h>
#include <manson/shell.h>
#include <manson/io.h>
#include <manson/config.h>
#include <manson/process.h>
#include <manson/syscall.h>
#include <manson/vfs.h>
#include <manson/console.h>
#include <manson/input.h>

static NORETURN void early_halt(const char *message) {
    serial_write(message);
    serial_write("\n");
    for (;;) cpu_halt();
}

static void status_screen(bool tests_ok) {
    if (fb_available()) fb_clear();
    kprintf("MANSON OS // PERFORMANCE CORE\n\n");
    kprintf("boot        %s\n", tests_ok ? "OK" : "DEGRADED");
    kprintf("cpu         %u/%u online\n", smp_online_count(), g_cpu_count);
    kprintf("memory      %llu MiB usable\n", (unsigned long long)(g_boot.usable_bytes / MiB));
    kprintf("scheduler   PER-CPU\n");
    kprintf("timer       %s\n", timer_mode_name());
    kprintf("rootfs      INITRAMFS (%llu files)\n",
            (unsigned long long)vfs_file_count());
    kprintf("mode        PERFORMANCE\n\n");
}

NORETURN void kmain(void) {
    irq_disable();
    serial_init();
    if (!boot_collect()) early_halt("MansonOS: incompatible/missing Limine responses");
    if (!smp_prepare(g_boot.mp)) early_halt("MansonOS: invalid Limine MP response");
    cpu_local_activate(0);
    if (!time_init(g_boot.tsc_hz))
        early_halt("MansonOS: unable to determine TSC frequency");
    fb_init(g_boot.framebuffer);
    KINFO("boot", "%s %s", MANSON_NAME, MANSON_VERSION);
    KINFO("boot", "loader=%s %s hhdm=%llx usable=%llu MiB framebuffer=%s",
          g_boot.bootloader_name, g_boot.bootloader_version,
          (unsigned long long)g_boot.hhdm_offset,
          (unsigned long long)(g_boot.usable_bytes / MiB), fb_available() ? "yes" : "no");

    cpu_detect_features();
    cpu_print_features();
    gdt_init();
    syscall_init_cpu();
    idt_init();
    early_alloc_init();
    if (!pmm_init(g_boot.memmap)) panic("PMM initialization failed");
    vmm_init();
    heap_init_cpu(0);
    if (!vfs_init()) panic("failed to mount built-in initramfs");
    sched_attach_bootstrap(false);
    if (!apic_init_global()) panic("APIC global initialization failed");
    if (!apic_init_local()) panic("local APIC unavailable");
    if (!timer_init_local()) panic("timer unavailable on BSP");
    if (!input_init()) panic("input core initialization failed");
    pic_keyboard_init();
    if (!ioapic_init_legacy()) panic("IOAPIC initialization failed");
    KINFO("input", "ps2 mouse=%s", ps2_mouse_init() ? "ready" : "unavailable");
    cpu_local_publish_ready(0);
    irq_enable();
    if (!pci_enumerate()) panic("PCI configuration initialization failed");
    KINFO("smp", "cpu0 lapic=%u ready", g_cpus[0].lapic_id);
    if (!smp_start()) panic("SMP startup timeout online=%u/%u", smp_online_count(), g_cpu_count);
    KINFO("smp", "all CPUs online=%u", smp_online_count());
    if (!time_sync_smp_tsc()) panic("TSC cross-CPU synchronization failed");
    KINFO("time", "tsc sync cpus=%u max_error=%lluns best_rtt=%lluns invariant=%u",
          g_cpu_count, (unsigned long long)time_tsc_max_error_ns(),
          (unsigned long long)time_tsc_max_rtt_ns(),
          g_cpu_features.invariant_tsc);

    bool tests_ok = selftest_run();
    status_screen(tests_ok);
    console_claim_userspace();
    shell_init();
    struct vfs_file init_file, fault_file;
    if (!vfs_lookup("/init", &init_file)) panic("initramfs missing /init");
    if (!vfs_lookup("/bin/fault_probe", &fault_file))
        panic("initramfs missing /bin/fault_probe");

    struct process *init = process_load_elf("init", init_file.data, init_file.size);
    if (!init) panic("failed to load /init ELF");
    struct process *fault_probe = process_load_elf(
        "fault_probe", fault_file.data, fault_file.size);
    if (!fault_probe) panic("failed to load /bin/fault_probe ELF");

    /* Console IRQs are routed to CPU0.  Keep PID1 there for input locality;
     * generic scheduler park/unpark makes remote wakeups correct as well. */
    uint32_t init_cpu = 0;
    uint32_t fault_cpu = g_cpu_count > 2 ? 2 : init_cpu;
    if (!uthread_create(init, init_cpu, BIT(init_cpu), 16, LATENCY_INTERACTIVE))
        panic("failed to create init user thread");
    if (!uthread_create(fault_probe, fault_cpu, BIT(fault_cpu), 16, LATENCY_INTERACTIVE))
        panic("failed to create fault probe user thread");
    for (;;) {
        shell_poll();
        sched_yield();
        irq_disable();
        shell_poll();
        /*
         * sched_yield() may resume this CPU0 bootstrap thread while another
         * local thread is still queued.  Do not halt with runnable work behind
         * us: that deadlocks cooperative scheduling until an unrelated IRQ.
         */
        if (sched_local_work_pending()) {
            irq_enable();
            continue;
        }
        __asm__ volatile("sti; hlt" ::: "memory");
    }
}
