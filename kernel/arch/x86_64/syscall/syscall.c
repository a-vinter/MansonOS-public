#include <manson/syscall.h>
#include <manson/io.h>
#include <manson/cpu.h>
#include <manson/sched.h>
#include <manson/process.h>
#include <manson/log.h>
#include <manson/interrupt.h>
#include <manson/console.h>
#include <manson/print.h>
#include <manson/vfs.h>
#include <manson/string.h>
#include <manson/input.h>
#include <manson/time.h>
#include <manson/display.h>

#define MSR_EFER  0xc0000080U
#define MSR_STAR  0xc0000081U
#define MSR_LSTAR 0xc0000082U
#define MSR_FMASK 0xc0000084U
#define EFER_SCE BIT(0)

extern void syscall_entry(void);

void syscall_init_cpu(void) {
    if (!g_cpu_features.syscall) panic("CPU lacks SYSCALL/SYSRET");
    /* SYSRET derives SS=STAR.user+8 (0x1b), CS=STAR.user+16 (0x23). */
    uint64_t star = ((uint64_t)0x13 << 48) | ((uint64_t)0x08 << 32);
    wrmsr(MSR_STAR, star);
    wrmsr(MSR_LSTAR, (uintptr_t)syscall_entry);
    /* No interrupt or direction/trace/alignment state before the stack switch. */
    wrmsr(MSR_FMASK, BIT(8) | BIT(9) | BIT(10) | BIT(14) | BIT(18));
    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SCE);
}

#define SYSCALL_PATH_MAX 128

static int64_t copy_user_path(struct process *process, uintptr_t address,
                              char path[SYSCALL_PATH_MAX]) {
    size_t copied = 0;
    while (copied < SYSCALL_PATH_MAX) {
        size_t chunk = PAGE_SIZE - (address & (PAGE_SIZE - 1));
        if (chunk > SYSCALL_PATH_MAX - copied) chunk = SYSCALL_PATH_MAX - copied;
        if (!process_copy_from_user(process, path + copied, address, chunk)) return -14;
        for (size_t i = 0; i < chunk; i++)
            if (path[copied + i] == '\0') return 0;
        copied += chunk;
        address += chunk;
    }
    return -36;
}

static uint64_t sys_open(struct process *process, uintptr_t path_address,
                         uint64_t flags) {
    if (flags != 0) return (uint64_t)-22;
    char path[SYSCALL_PATH_MAX];
    int64_t copied = copy_user_path(process, path_address, path);
    if (copied < 0) return (uint64_t)copied;
    return (uint64_t)process_file_open(process, path);
}

static uint64_t sys_spawn(struct process *process, uintptr_t path_address,
                          uint64_t flags) {
    if (flags != 0) return (uint64_t)-22;
    char path[SYSCALL_PATH_MAX];
    int64_t copied = copy_user_path(process, path_address, path);
    if (copied < 0) return (uint64_t)copied;
    /* Same-CPU placement makes wait blocking deterministic: the child cannot
     * run until its parent enters the scheduler from WAITPID. */
    return (uint64_t)process_spawn(process, path, cpu_id());
}


static uint64_t sys_readdir(struct process *process, uint64_t index,
                            uintptr_t address, size_t capacity) {
    const struct vfs_file *file = vfs_file_at((size_t)index);
    if (!file) return 0;
    size_t length = strlen(file->path);
    if (capacity <= length) return (uint64_t)-34;
    if (!process_copy_to_user(process, address, file->path, length + 1))
        return (uint64_t)-14;
    return (uint64_t)length;
}

static uint64_t sys_console_write(struct process *process, int64_t fd,
                                  uintptr_t address, size_t length) {
    if (fd != 1 && fd != 2) return (uint64_t)-9;
    if (length > 4096) return (uint64_t)-22;
    size_t total = length;
    char buffer[256];
    while (length) {
        size_t chunk = length < sizeof(buffer) ? length : sizeof(buffer);
        if (!process_copy_from_user(process, buffer, address, chunk))
            return (uint64_t)-14;
        console_write(buffer, chunk);
        address += chunk;
        length -= chunk;
    }
    return total;
}

static uint64_t sys_console_read(struct process *process, uintptr_t address,
                                 size_t length) {
    if (length == 0) return 0;
    if (length > 4096) return (uint64_t)-22;
    char buffer[256];
    size_t request = length < sizeof(buffer) ? length : sizeof(buffer);
    int64_t got = console_input_read(buffer, request);
    if (got < 0) return (uint64_t)got;
    if (!process_copy_to_user(process, address, buffer, (size_t)got))
        return (uint64_t)-14;
    return (uint64_t)got;
}

static uint64_t sys_debug_write(struct process *process, uintptr_t address,
                                size_t length) {
    if (length > 4096) return (uint64_t)-22;
    size_t total = length;
    char buffer[256];
    while (length) {
        size_t chunk = length < sizeof(buffer) - 1 ? length : sizeof(buffer) - 1;
        if (!process_copy_from_user(process, buffer, address, chunk))
            return (uint64_t)-14;
        buffer[chunk] = '\0';
        KINFO("user", "pid=%llu %s", (unsigned long long)process->id, buffer);
        address += chunk;
        length -= chunk;
    }
    return total;
}

static bool input_request_bytes(size_t count, size_t *bytes) {
    if (!bytes || count > MANSON_INPUT_SYSCALL_MAX) return false;
    *bytes = count * sizeof(struct manson_input_event);
    return true;
}

static struct manson_input_event input_event_to_abi(
    const struct input_event *event) {
    return (struct manson_input_event) {
        .type = event->type,
        .code = event->code,
        .state = event->state,
        .reserved = 0,
        .modifiers = event->modifiers,
        .x = event->x,
        .y = event->y,
    };
}

static uint64_t sys_input_read(struct process *process, uintptr_t address,
                               size_t count, uint64_t flags) {
    if (flags != 0) return (uint64_t)-22;
    size_t bytes;
    if (!input_request_bytes(count, &bytes)) return (uint64_t)-22;
    if (!count) return 0;
    if (!process_user_range_writable(process, address, bytes))
        return (uint64_t)-14;

    struct input_event events[MANSON_INPUT_SYSCALL_MAX];
    int64_t got = input_read(process, events, count);
    if (got < 0) return (uint64_t)got;
    if ((size_t)got > count) panic("native input returned oversized batch");

    struct manson_input_event output[MANSON_INPUT_SYSCALL_MAX];
    for (size_t i = 0; i < (size_t)got; i++)
        output[i] = input_event_to_abi(&events[i]);
    if (!process_copy_to_user(process, address, output,
                              (size_t)got * sizeof(output[0])))
        return (uint64_t)-14;
    return (uint64_t)got;
}

static uint64_t sys_input_poll(struct process *process, uintptr_t address,
                               size_t count, uint64_t flags) {
    if (flags != 0) return (uint64_t)-22;
    size_t bytes;
    if (!input_request_bytes(count, &bytes)) return (uint64_t)-22;
    if (!count) return 0;
    if (!process_user_range_writable(process, address, bytes))
        return (uint64_t)-14;

    struct input_event events[MANSON_INPUT_SYSCALL_MAX];
    int64_t got = input_poll(process, events, count);
    if (got < 0) return (uint64_t)got;
    if ((size_t)got > count) panic("native input poll returned oversized batch");

    struct manson_input_event output[MANSON_INPUT_SYSCALL_MAX];
    for (size_t i = 0; i < (size_t)got; i++)
        output[i] = input_event_to_abi(&events[i]);
    if (!process_copy_to_user(process, address, output,
                              (size_t)got * sizeof(output[0])))
        return (uint64_t)-14;
    return (uint64_t)got;
}

static uint64_t sys_display_info(struct process *process,
                                 uintptr_t user_info) {
    struct manson_display_info info;
    int64_t result = display_info(process, &info);
    if (result < 0) return (uint64_t)result;
    if (!process_copy_to_user(process, user_info, &info, sizeof(info)))
        return (uint64_t)-14;
    return 0;
}

bool syscall_input_selftest(void) {
    static_assert(sizeof(struct manson_input_event) == 20);
    static_assert(sizeof(struct input_event) == sizeof(struct manson_input_event));
    static_assert(offsetof(struct manson_input_event, modifiers) == 8);
    static_assert(offsetof(struct manson_input_event, x) == 12);
    static_assert(offsetof(struct manson_input_event, y) == 16);
    static_assert(MANSON_SYS_INPUT_POLL == 24);

    size_t bytes = 0;
    struct input_event event = {
        .type = INPUT_EVENT_KEY,
        .code = INPUT_KEY_A,
        .state = INPUT_SWITCH_REPEAT,
        .reserved = UINT16_MAX,
        .modifiers = INPUT_MOD_CTRL,
        .x = -7,
        .y = 9,
    };
    struct manson_input_event output = input_event_to_abi(&event);
    bool ok = input_request_bytes(0, &bytes) && bytes == 0 &&
        input_request_bytes(MANSON_INPUT_SYSCALL_MAX, &bytes) &&
        bytes == MANSON_INPUT_SYSCALL_MAX * sizeof(output) &&
        !input_request_bytes(MANSON_INPUT_SYSCALL_MAX + 1U, &bytes) &&
        output.type == event.type && output.code == event.code &&
        output.state == event.state && output.reserved == 0 &&
        output.modifiers == event.modifiers && output.x == event.x &&
        output.y == event.y;
    if (ok)
        kprintf("TEST-DIAG input.syscall acquire=12 read=13 release=14 poll=24 "
                "event_size=20 max_batch=8 reserved=zero bounds=ok\n");
    return ok;
}

uint64_t syscall_dispatch(struct syscall_frame *frame) {
    cpu_current()->stats.syscalls++;
    struct thread *thread = sched_current();
    if (!thread || !thread->process) panic("syscall outside a user thread");
    if (frame->user_rip >= VMM_USER_TOP || frame->user_rsp >= VMM_USER_TOP)
        sched_exit_current(-14);

    switch (frame->rax) {
        case MANSON_SYS_DEBUG_WRITE:
            return sys_debug_write(thread->process, frame->rdi, frame->rsi);
        case MANSON_SYS_EXIT:
            sched_exit_current((int64_t)frame->rdi);
        case MANSON_SYS_YIELD:
            sched_yield();
            return 0;
        case MANSON_SYS_OPEN:
            return sys_open(thread->process, frame->rdi, frame->rsi);
        case MANSON_SYS_READ:
            if ((int64_t)frame->rdi == 0)
                return sys_console_read(thread->process, frame->rsi, frame->rdx);
            return (uint64_t)process_file_read(thread->process, (int64_t)frame->rdi,
                                               frame->rsi, frame->rdx);
        case MANSON_SYS_CLOSE:
            return (uint64_t)process_file_close(thread->process, (int64_t)frame->rdi);
        case MANSON_SYS_SPAWN:
            return sys_spawn(thread->process, frame->rdi, frame->rsi);
        case MANSON_SYS_WAITPID:
            return (uint64_t)process_wait_child(thread->process, frame->rdi,
                                                frame->rsi);
        case MANSON_SYS_WRITE:
            if ((int64_t)frame->rdi == 1 || (int64_t)frame->rdi == 2)
                return sys_console_write(thread->process, (int64_t)frame->rdi,
                                         frame->rsi, frame->rdx);
            return (uint64_t)process_file_write(thread->process,
                                                (int64_t)frame->rdi,
                                                frame->rsi, frame->rdx);
        case MANSON_SYS_CONSOLE_RELEASE:
            if (thread->process->id != 1) return (uint64_t)-1;
            console_release_userspace();
            return 0;
        case MANSON_SYS_READDIR:
            return sys_readdir(thread->process, frame->rdi, frame->rsi, frame->rdx);
        case MANSON_SYS_SLEEP_NS:
            return (uint64_t)sched_sleep_ns(frame->rdi);
        case MANSON_SYS_INPUT_ACQUIRE:
            if (frame->rdi || frame->rsi || frame->rdx)
                return (uint64_t)-22;
            return (uint64_t)input_acquire(thread->process);
        case MANSON_SYS_INPUT_READ:
            return sys_input_read(thread->process, frame->rdi, frame->rsi,
                                  frame->rdx);
        case MANSON_SYS_INPUT_RELEASE:
            if (frame->rdi || frame->rsi || frame->rdx)
                return (uint64_t)-22;
            return (uint64_t)input_release(thread->process);
        case MANSON_SYS_TIME_MONOTONIC_NS:
            if (frame->rdi || frame->rsi || frame->rdx || frame->r10 ||
                frame->r8 || frame->r9)
                return (uint64_t)-22;
            return monotonic_ns();
        case MANSON_SYS_FILE_SIZE:
            return (uint64_t)process_file_size(thread->process,
                                               (int64_t)frame->rdi);
        case MANSON_SYS_FILE_READ_AT:
            return (uint64_t)process_file_read_at(
                thread->process, (int64_t)frame->rdi, frame->rsi,
                (size_t)frame->rdx, frame->r10);
        case MANSON_SYS_VM_ALLOC:
            if (frame->rdx || frame->r10 || frame->r8 || frame->r9)
                return (uint64_t)-22;
            return (uint64_t)process_vm_alloc(thread->process,
                                              (size_t)frame->rdi,
                                              frame->rsi);
        case MANSON_SYS_VM_RELEASE:
            if (frame->rdx || frame->r10 || frame->r8 || frame->r9)
                return (uint64_t)-22;
            return (uint64_t)process_vm_release(thread->process, frame->rdi,
                                                (size_t)frame->rsi);
        case MANSON_SYS_DISPLAY_ACQUIRE:
            if (frame->rdi || frame->rsi || frame->rdx || frame->r10 ||
                frame->r8 || frame->r9)
                return (uint64_t)-22;
            return (uint64_t)display_acquire(thread->process);
        case MANSON_SYS_DISPLAY_INFO:
            if (frame->rsi || frame->rdx || frame->r10 || frame->r8 ||
                frame->r9)
                return (uint64_t)-22;
            return sys_display_info(thread->process, frame->rdi);
        case MANSON_SYS_DISPLAY_PRESENT:
            if (frame->rsi > UINT32_MAX || frame->rdx > UINT32_MAX ||
                frame->r10 > UINT32_MAX || frame->r8 || frame->r9)
                return (uint64_t)-22;
            return (uint64_t)display_present(
                thread->process, frame->rdi, (uint32_t)frame->rsi,
                (uint32_t)frame->rdx, (uint32_t)frame->r10);
        case MANSON_SYS_DISPLAY_RELEASE:
            if (frame->rdi || frame->rsi || frame->rdx || frame->r10 ||
                frame->r8 || frame->r9)
                return (uint64_t)-22;
            return (uint64_t)display_release(thread->process);
        case MANSON_SYS_INPUT_POLL:
            return sys_input_poll(thread->process, frame->rdi, frame->rsi,
                                  frame->rdx);
        default:
            return (uint64_t)-38;
    }
}
