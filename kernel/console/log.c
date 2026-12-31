#include <manson/log.h>
#include <manson/print.h>
#include <manson/console.h>
#include <manson/time.h>
#include <manson/cpu.h>

static const char *const names[] = { "TRACE", "DEBUG", "INFO ", "WARN ", "ERROR", "PANIC" };

void log_emit(enum log_level level, const char *component, const char *fmt, ...) {
    uint64_t us = monotonic_ns() / 1000;
    uint64_t irq_flags = print_record_begin();

    /*
     * The framebuffer is the foreground human console, not the kernel log sink.
     * Keep boot/monitor diagnostics visible while the kernel owns the console,
     * but once userspace claims it route normal kernel logs to serial only.
     * Panic-level output always remains visible on both sinks.
     */
    bool framebuffer = level == LOG_PANIC || !console_userspace_active();
    if (framebuffer)
        kprintf_record("[%06llu.%06llu] [cpu%u] %s %s: ",
                       (unsigned long long)(us / 1000000),
                       (unsigned long long)(us % 1000000), cpu_id(), names[level], component);
    else
        kserial_printf_record("[%06llu.%06llu] [cpu%u] %s %s: ",
                              (unsigned long long)(us / 1000000),
                              (unsigned long long)(us % 1000000), cpu_id(), names[level], component);

    va_list ap;
    va_start(ap, fmt);
    if (framebuffer) kvprintf_record(fmt, ap);
    else kserial_vprintf_record(fmt, ap);
    va_end(ap);
    if (framebuffer) kprintf_record("\n");
    else kserial_printf_record("\n");
    print_record_end(irq_flags);
}
