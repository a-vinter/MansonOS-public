#ifndef MANSON_PROCESS_H
#define MANSON_PROCESS_H

#include <manson/types.h>
#include <manson/vmm.h>
#include <manson/vfs.h>

enum process_state { PROCESS_LOADING, PROCESS_RUNNABLE, PROCESS_EXITED, PROCESS_FAULTED };
enum process_termination_reason { PROCESS_TERM_NONE, PROCESS_TERM_EXIT, PROCESS_TERM_FAULT };

#define MANSON_PROCESS_MAX_FILES 16
#define MANSON_PROCESS_MAX_VM_REGIONS 16U
#define MANSON_PROCESS_VM_MAX_REGION_PAGES 4096U
#define MANSON_PROCESS_VM_MAX_TOTAL_PAGES 8192U

enum process_mapping_kind {
    PROCESS_MAPPING_IMAGE,
    PROCESS_MAPPING_STACK,
    PROCESS_MAPPING_ANONYMOUS,
};

struct process_fault {
    uint64_t vector;
    uint64_t error;
    uintptr_t rip;
    uintptr_t address;
    bool address_valid;
};

struct process_mapping {
    struct process_mapping *next;
    uintptr_t virt;
    uint64_t phys;
    uint64_t flags;
    enum process_mapping_kind kind;
};

struct process_vm_region {
    uintptr_t base;
    uint32_t pages;
    bool active;
};

struct process_fd {
    struct vfs_open_file file;
    size_t offset;
    bool open;
    bool io_busy;
};

struct process {
    struct vmm_space address_space;
    struct process_mapping *mappings;
    spinlock_t vm_lock;
    struct process_vm_region vm_regions[MANSON_PROCESS_MAX_VM_REGIONS];
    uint32_t anonymous_pages;
    spinlock_t files_lock;
    struct process_fd files[MANSON_PROCESS_MAX_FILES];
    uint64_t id;
    const char *name;
    uintptr_t entry;
    uintptr_t user_stack;
    int64_t exit_status;
    enum process_termination_reason termination_reason;
    struct process_fault fault;
    _Atomic uint32_t thread_count;
    _Atomic enum process_state state;
};

struct process *process_load_elf(const char *name, const uint8_t *image, size_t image_size);
bool process_elf_selftest(void);
void process_record_exit(struct process *process, int64_t status);
void process_record_fault(struct process *process, const struct process_fault *fault);
void process_destroy(struct process *process);
bool process_copy_from_user(struct process *process, void *dst,
                            uintptr_t user_src, size_t length);
bool process_copy_to_user(struct process *process, uintptr_t user_dst,
                          const void *src, size_t length);
bool process_user_range_readable(struct process *process, uintptr_t user_src,
                                 size_t length);
bool process_user_range_writable(struct process *process, uintptr_t user_dst,
                                 size_t length);
bool process_user_copy_selftest(void);
int64_t process_vm_alloc(struct process *process, size_t pages, uint64_t flags);
int64_t process_vm_release(struct process *process, uintptr_t base,
                           size_t pages);
bool process_vm_selftest(void);
int64_t process_file_open(struct process *process, const char *path);
int64_t process_file_read(struct process *process, int64_t fd,
                          uintptr_t user_dst, size_t length);
int64_t process_file_size(struct process *process, int64_t fd);
int64_t process_file_read_at(struct process *process, int64_t fd,
                             uintptr_t user_dst, size_t length,
                             uint64_t offset);
int64_t process_file_write(struct process *process, int64_t fd,
                           uintptr_t user_src, size_t length);
int64_t process_file_close(struct process *process, int64_t fd);
int64_t process_spawn(struct process *parent, const char *path, uint32_t cpu);
int64_t process_wait_child(struct process *parent, uint64_t child_pid,
                           uintptr_t user_status);
void process_publish_termination(struct process *process);
bool process_file_random_access_selftest(void);

#endif
