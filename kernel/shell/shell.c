#include <manson/shell.h>
#include <manson/serial.h>
#include <manson/interrupt.h>
#include <manson/framebuffer.h>
#include <manson/print.h>
#include <manson/string.h>
#include <manson/config.h>
#include <manson/cpu.h>
#include <manson/pmm.h>
#include <manson/heap.h>
#include <manson/pci.h>
#include <manson/sched.h>
#include <manson/time.h>
#include <manson/stats.h>
#include <manson/bench.h>
#include <manson/qemu.h>
#include <manson/vfs.h>
#include <manson/console.h>
#include <manson/storage.h>

static char line[128];
static size_t length;
static bool suspended;

static void prompt(void) { kprintf("manson> "); }

static void help(void) {
    kprintf("help clear version | cpu mem devices volumes sched ps uptime ls | bench [ring|pmm|heap|switch] | stats | panic reboot shutdown\n");
}


static void list_files(void) {
    kprintf("path bytes\n");
    for (size_t i = 0; i < vfs_file_count(); i++) {
        const struct vfs_file *file = vfs_file_at(i);
        if (file) kprintf("/%s %llu\n", file->path, (unsigned long long)file->size);
    }
}

static void execute(void) {
    line[length] = '\0';
    if (!length) { prompt(); return; }
    if (!strcmp(line, "help")) help();
    else if (!strcmp(line, "clear")) { serial_write("\x1b[2J\x1b[H"); fb_clear(); }
    else if (!strcmp(line, "version")) kprintf("%s %s x86_64\n", MANSON_NAME, MANSON_VERSION);
    else if (!strcmp(line, "cpu")) cpu_print_features();
    else if (!strcmp(line, "mem")) { pmm_print_stats(); heap_print_stats(); }
    else if (!strcmp(line, "devices")) {
        pci_print_devices();
        storage_print_devices();
    }
    else if (!strcmp(line, "volumes")) storage_print_volumes();
    else if (!strcmp(line, "sched")) sched_print();
    else if (!strcmp(line, "ps")) sched_ps();
    else if (!strcmp(line, "ls")) list_files();
    else if (!strcmp(line, "uptime")) {
        uint64_t ms = monotonic_ns() / 1000000ULL;
        kprintf("uptime=%llu.%03llu s\n", (unsigned long long)(ms / 1000),
                (unsigned long long)(ms % 1000));
    }
    else if (!strcmp(line, "bench")) bench_run("all");
    else if (!strncmp(line, "bench ", 6)) bench_run(line + 6);
    else if (!strcmp(line, "stats")) stats_print();
    else if (!strcmp(line, "panic")) panic("requested by monitor");
    else if (!strcmp(line, "reboot")) reboot();
    else if (!strcmp(line, "shutdown")) qemu_exit(0x10);
    else kprintf("unknown command: %s\n", line);
    prompt();
}

static void accept(char c) {
    if (c == '\r') c = '\n';
    if (c == '\n') {
        kprintf("\n");
        execute();
        length = 0;
    } else if (c == '\b' || c == 0x7f) {
        if (length) { length--; kprintf("\b \b"); }
    } else if (c >= 32 && c < 127 && length + 1 < sizeof(line)) {
        line[length++] = c;
        kprintf("%c", c);
    }
}

void shell_init(void) {
    length = 0;
    suspended = console_userspace_active();
    if (!suspended) { help(); prompt(); }
}

void shell_poll(void) {
    if (console_userspace_active()) {
        suspended = true;
        return;
    }
    if (suspended) {
        suspended = false;
        length = 0;
        kprintf("\nMANSON kernel monitor\n");
        help();
        prompt();
    }
    char c;
    while (console_input_getc_nonblock(&c)) accept(c);
}
