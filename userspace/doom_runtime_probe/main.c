#include <manson/runtime.h>
#include <stdint.h>
#include <stddef.h>

#define NS_PER_MS UINT64_C(1000000)
#define CLOCK_SLEEP_NS (UINT64_C(10) * NS_PER_MS)

static bool debug_literal(const char *text, size_t length) {
    return manson_debug_write(text, length) == (int64_t)length;
}

#define DEBUG_LITERAL(text) debug_literal((text), sizeof(text) - 1U)
#define USER_PAGE_BYTES 4096U

static bool bytes_equal(const uint8_t *left, const uint8_t *right,
                        size_t length) {
    for (size_t i = 0; i < length; i++)
        if (left[i] != right[i]) return false;
    return true;
}

static bool file_runtime_test(void) {
    static const char self_path[] = "/bin/doom_runtime_probe";
    static const char disk_path[] = "/disk/HELLO.TXT";
    static const uint8_t elf_magic[7] = {0x7f, 'E', 'L', 'F', 2, 1, 1};
    static const uint8_t disk_text[] = "Hello from MansonOS FAT32!\n";
    uint8_t buffer[7];

    int64_t fd = manson_open(self_path);
    if (fd < 3) return false;
    int64_t size = manson_file_size(fd);
    bool ok = size > (int64_t)sizeof(elf_magic) &&
        manson_file_read_at(fd, buffer + 4, 3, 4) == 3 &&
        bytes_equal(buffer + 4, elf_magic + 4, 3) &&
        manson_file_read_at(fd, buffer, 4, 0) == 4 &&
        bytes_equal(buffer, elf_magic, 4) &&
        manson_read(fd, buffer, sizeof(buffer)) == (int64_t)sizeof(buffer) &&
        bytes_equal(buffer, elf_magic, sizeof(buffer));
    if (manson_close(fd) != 0) return false;
    if (!ok) return false;

    fd = manson_open(disk_path);
    if (fd < 3) return false;
    size = manson_file_size(fd);
    ok = size == (int64_t)(sizeof(disk_text) - 1U) &&
        manson_file_read_at(fd, buffer, 4, 6) == 4 &&
        bytes_equal(buffer, disk_text + 6, 4) &&
        manson_file_read_at(fd, buffer, 5, 0) == 5 &&
        bytes_equal(buffer, disk_text, 5) &&
        manson_read(fd, buffer, 5) == 5 &&
        bytes_equal(buffer, disk_text, 5);
    if (manson_close(fd) != 0) return false;
    return ok;
}

static bool vm_runtime_test(void) {
    int64_t allocation = manson_vm_alloc(2, 0);
    if (allocation < 0 || ((uintptr_t)allocation & (USER_PAGE_BYTES - 1U)))
        return false;
    uint8_t *memory = (uint8_t *)(uintptr_t)allocation;
    for (size_t i = 0; i < 2U * USER_PAGE_BYTES; i++)
        if (memory[i] != 0) return false;

    for (size_t i = 0; i < 2U * USER_PAGE_BYTES; i++)
        memory[i] = (uint8_t)(0x5aU ^ (uint8_t)i ^ (uint8_t)(i >> 8));
    for (size_t i = 0; i < 2U * USER_PAGE_BYTES; i++)
        if (memory[i] !=
            (uint8_t)(0x5aU ^ (uint8_t)i ^ (uint8_t)(i >> 8)))
            return false;

    if (manson_vm_release((uintptr_t)memory, 1) != -22 ||
        manson_vm_release((uintptr_t)memory + USER_PAGE_BYTES, 1) != -22 ||
        manson_vm_release((uintptr_t)memory, 2) != 0)
        return false;

    int64_t reused = manson_vm_alloc(2, 0);
    if (reused != allocation) return false;
    memory = (uint8_t *)(uintptr_t)reused;
    for (size_t i = 0; i < 2U * USER_PAGE_BYTES; i++)
        if (memory[i] != 0) return false;
    if (manson_vm_release((uintptr_t)memory, 2) != 0)
        return false;

    /* This region is deliberately process-owned and released on exit. */
    allocation = manson_vm_alloc(1, 0);
    if (allocation < 0) return false;
    *(volatile uint8_t *)(uintptr_t)allocation = 0xa5U;
    return manson_vm_alloc(0, 0) == -22 &&
           manson_vm_alloc(1, 1) == -22;
}

long doom_runtime_probe_main(void) {
    uint64_t first = manson_monotonic_ns();
    uint64_t second = manson_monotonic_ns();
    if (second < first)
        return 20;

    uint64_t before_sleep = manson_monotonic_ns();
    if (manson_sleep_ns(CLOCK_SLEEP_NS) != 0)
        return 21;
    uint64_t after_sleep = manson_monotonic_ns();
    if (after_sleep < before_sleep ||
        after_sleep - before_sleep < CLOCK_SLEEP_NS)
        return 22;

    if (!DEBUG_LITERAL("USERSPACE DOOM-RUNTIME clock=ok sleep=ok"))
        return 23;
    if (!file_runtime_test())
        return 24;
    if (!DEBUG_LITERAL(
            "USERSPACE DOOM-RUNTIME file_size=ok read_at=ok cursor=preserved"))
        return 25;
    if (!vm_runtime_test())
        return 26;
    if (!DEBUG_LITERAL(
            "USERSPACE DOOM-RUNTIME vm=ok zero=ok rw=ok release=ok"))
        return 27;
    return 0;
}
