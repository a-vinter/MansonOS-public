#include <manson/process.h>
#include <manson/boot.h>
#include <manson/heap.h>
#include <manson/pmm.h>
#include <manson/string.h>
#include <manson/log.h>
#include <manson/interrupt.h>
#include <manson/vfs.h>
#include <manson/sched.h>
#include <manson/config.h>
#include <manson/print.h>
#include <manson/input.h>
#include <manson/display.h>

#define ELF_PT_LOAD 1
#define ELF_PF_X BIT(0)
#define ELF_PF_W BIT(1)
#define ELF_ET_EXEC 2
#define ELF_EM_X86_64 62
#define USER_STACK_TOP 0x00007ffffff00000ULL
#define USER_STACK_PAGES 8
#define USER_VM_ARENA_BASE UINT64_C(0x0000600000000000)
#define USER_VM_SLOT_BYTES \
    ((uintptr_t)MANSON_PROCESS_VM_MAX_REGION_PAGES * PAGE_SIZE)
#define PROCESS_FILE_IO_STAGE_BYTES 512U

static_assert(USER_VM_ARENA_BASE +
                  MANSON_PROCESS_MAX_VM_REGIONS * USER_VM_SLOT_BYTES <
              USER_STACK_TOP);

struct elf64_ehdr {
    unsigned char ident[16];
    uint16_t type, machine;
    uint32_t version;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} PACKED;

struct elf64_phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} PACKED;

static _Atomic uint64_t next_pid = 1;

struct child_wait_event {
    uint64_t parent_pid;
    uint64_t child_pid;
    int64_t status;
    struct thread *waiter;
    bool used;
    bool ready;
};

/*
 * Exit results are parent-owned scalar events, not references to child process
 * objects.  This lets the normal CPU-owned reaper destroy a child immediately
 * after its last thread is switched away while waitpid still has a stable
 * result to consume.  PIDs are monotonic, so removing an orphaned event cannot
 * alias a later process.
 */
static struct child_wait_event child_waits[MANSON_MAX_THREADS];
static spinlock_t child_wait_lock = SPINLOCK_INIT;

static struct child_wait_event *find_child_wait(uint64_t parent_pid,
                                                uint64_t child_pid) {
    for (size_t i = 0; i < ARRAY_LEN(child_waits); i++) {
        struct child_wait_event *event = &child_waits[i];
        if (event->used && event->parent_pid == parent_pid &&
            event->child_pid == child_pid)
            return event;
    }
    return NULL;
}

static bool reserve_child_wait(uint64_t parent_pid, uint64_t child_pid) {
    bool reserved = false;
    spin_lock(&child_wait_lock);
    for (size_t i = 0; i < ARRAY_LEN(child_waits); i++) {
        if (child_waits[i].used) continue;
        child_waits[i] = (struct child_wait_event) {
            .parent_pid = parent_pid,
            .child_pid = child_pid,
            .used = true,
        };
        reserved = true;
        break;
    }
    spin_unlock(&child_wait_lock);
    return reserved;
}

static void cancel_child_wait(uint64_t parent_pid, uint64_t child_pid) {
    spin_lock(&child_wait_lock);
    struct child_wait_event *event = find_child_wait(parent_pid, child_pid);
    if (event) *event = (struct child_wait_event) {0};
    spin_unlock(&child_wait_lock);
}

static void forget_parent_waits(uint64_t parent_pid) {
    spin_lock(&child_wait_lock);
    for (size_t i = 0; i < ARRAY_LEN(child_waits); i++) {
        if (child_waits[i].used && child_waits[i].parent_pid == parent_pid)
            child_waits[i] = (struct child_wait_event) {0};
    }
    spin_unlock(&child_wait_lock);
}

static bool range_ok(uint64_t offset, uint64_t length, uint64_t size) {
    return offset <= size && length <= size - offset;
}

static bool map_owned_page(struct process *process, uintptr_t virt,
                           uint64_t flags, enum process_mapping_kind kind) {
    struct process_mapping *mapping = kalloc(sizeof(*mapping));
    if (!mapping) return false;
    uint64_t phys = pmm_alloc_page();
    if (!phys) { kfree(mapping); return false; }
    memset(phys_to_hhdm(phys), 0, PAGE_SIZE);
    if (!vmm_space_map4k(&process->address_space, virt, phys, flags | VMM_USER)) {
        pmm_free_page(phys);
        kfree(mapping);
        return false;
    }
    *mapping = (struct process_mapping) {
        .next = process->mappings, .virt = virt, .phys = phys,
        .flags = flags | VMM_USER, .kind = kind,
    };
    process->mappings = mapping;
    return true;
}

static bool copy_into_space(struct process *process, uintptr_t dst,
                            const void *source, size_t length) {
    const uint8_t *src = source;
    while (length) {
        uint64_t phys;
        if (!vmm_space_translate(&process->address_space, dst, &phys, NULL)) return false;
        size_t chunk = PAGE_SIZE - (dst & (PAGE_SIZE - 1));
        if (chunk > length) chunk = length;
        memcpy(phys_to_hhdm(phys), src, chunk);
        dst += chunk;
        src += chunk;
        length -= chunk;
    }
    return true;
}

static struct process_mapping *find_owned_mapping(struct process *process,
                                                  uintptr_t virt) {
    for (struct process_mapping *mapping = process->mappings; mapping;
         mapping = mapping->next)
        if (mapping->virt == virt) return mapping;
    return NULL;
}

static bool unmap_owned_page(struct process *process, uintptr_t virt,
                             enum process_mapping_kind kind) {
    struct process_mapping **link = &process->mappings;
    while (*link && ((*link)->virt != virt || (*link)->kind != kind))
        link = &(*link)->next;
    if (!*link) return false;

    struct process_mapping *mapping = *link;
    if (!vmm_space_unmap(&process->address_space, virt)) return false;
    *link = mapping->next;
    pmm_free_page(mapping->phys);
    kfree(mapping);
    return true;
}

static bool merge_load_flags(uint64_t old_flags, uint64_t new_flags,
                             uint64_t *merged) {
    bool write = ((old_flags | new_flags) & VMM_WRITE) != 0;
    bool executable = !(old_flags & VMM_NX) || !(new_flags & VMM_NX);
    if (write && executable) return false;
    *merged = VMM_USER | (write ? VMM_WRITE : 0) |
              (executable ? 0 : VMM_NX);
    return true;
}

static bool prepare_load_segment(struct process *process, size_t image_size,
                                 const struct elf64_phdr *ph) {
    if (ph->filesz > ph->memsz || !range_ok(ph->offset, ph->filesz, image_size))
        return false;
    if (ph->align > 1 && ((ph->align & (ph->align - 1)) != 0 ||
                         ((ph->vaddr - ph->offset) & (ph->align - 1)) != 0))
        return false;
    if ((ph->flags & (ELF_PF_W | ELF_PF_X)) == (ELF_PF_W | ELF_PF_X))
        return false;
    if (ph->vaddr < PAGE_SIZE || ph->vaddr >= VMM_USER_TOP ||
        ph->memsz > VMM_USER_TOP - ph->vaddr)
        return false;
    if (!ph->memsz) return true;

    uintptr_t first = ALIGN_DOWN(ph->vaddr, PAGE_SIZE);
    uintptr_t end = ALIGN_UP(ph->vaddr + ph->memsz, PAGE_SIZE);
    if (end > USER_STACK_TOP - (USER_STACK_PAGES + 1) * PAGE_SIZE) return false;

    uint64_t final_flags = (ph->flags & ELF_PF_W ? VMM_WRITE : 0) |
                           (ph->flags & ELF_PF_X ? 0 : VMM_NX) | VMM_USER;
    for (uintptr_t page = first; page < end; page += PAGE_SIZE) {
        struct process_mapping *mapping = find_owned_mapping(process, page);
        if (!mapping) {
            /* Build every load page writable+NX.  All file bytes are copied only
             * after the complete PT_LOAD layout has been admitted. */
            if (!map_owned_page(process, page, VMM_WRITE | VMM_NX,
                                PROCESS_MAPPING_IMAGE))
                return false;
            process->mappings->flags = final_flags;
            continue;
        }

        /* Different PT_LOAD byte ranges may share one hardware page because ELF
         * segment boundaries need not be page-aligned.  Reuse the owned page and
         * merge the eventual leaf permissions.  A writable+executable union
         * remains forbidden: one x86 page cannot honor that overlap without
         * weakening the loader's W^X contract. */
        uint64_t merged;
        if (!merge_load_flags(mapping->flags, final_flags, &merged)) return false;
        mapping->flags = merged;
    }
    return true;
}

static bool copy_load_segment(struct process *process, const uint8_t *image,
                              const struct elf64_phdr *ph) {
    if (!ph->filesz) return true;
    return copy_into_space(process, ph->vaddr, image + ph->offset, ph->filesz);
}

static bool load_elf(struct process *process, const uint8_t *image, size_t size) {
    if (size < sizeof(struct elf64_ehdr)) return false;
    const struct elf64_ehdr *eh = (const void *)image;
    static const unsigned char magic[7] = { 0x7f, 'E', 'L', 'F', 2, 1, 1 };
    if (memcmp(eh->ident, magic, sizeof(magic)) != 0 ||
        eh->type != ELF_ET_EXEC || eh->machine != ELF_EM_X86_64 ||
        eh->version != 1 || eh->ehsize != sizeof(*eh) ||
        eh->phentsize != sizeof(struct elf64_phdr) || eh->phnum == 0 ||
        !range_ok(eh->phoff, (uint64_t)eh->phnum * eh->phentsize, size))
        return false;

    bool loaded = false;
    for (uint16_t i = 0; i < eh->phnum; i++) {
        const struct elf64_phdr *ph =
            (const void *)(image + eh->phoff + (uint64_t)i * eh->phentsize);
        if (ph->type != ELF_PT_LOAD) continue;
        if (!prepare_load_segment(process, size, ph)) return false;
        loaded = true;
    }
    if (!loaded) return false;

    /* All unique pages are zero-filled before any segment bytes are copied.
     * This preserves BSS zero-fill while allowing page-aligned PT_LOAD overlap. */
    for (uint16_t i = 0; i < eh->phnum; i++) {
        const struct elf64_phdr *ph =
            (const void *)(image + eh->phoff + (uint64_t)i * eh->phentsize);
        if (ph->type == ELF_PT_LOAD && !copy_load_segment(process, image, ph))
            return false;
    }

    /* At this point process->mappings contains only ELF load pages.  Tighten each
     * unique leaf exactly once using the merged permissions recorded above. */
    for (struct process_mapping *mapping = process->mappings; mapping;
         mapping = mapping->next)
        if (!vmm_space_protect(&process->address_space, mapping->virt,
                               mapping->flags))
            return false;

    uint64_t entry_phys, entry_flags;
    if (eh->entry >= VMM_USER_TOP ||
        !vmm_space_translate(&process->address_space, eh->entry,
                             &entry_phys, &entry_flags) ||
        !(entry_flags & VMM_USER) || (entry_flags & VMM_NX))
        return false;
    process->entry = eh->entry;
    return true;
}

static struct process *loader_test_process(void) {
    struct process *process = kalloc(sizeof(*process));
    if (!process) return NULL;
    memset(process, 0, sizeof(*process));
    atomic_flag_clear_explicit(&process->files_lock.flag, memory_order_relaxed);
    atomic_flag_clear_explicit(&process->vm_lock.flag, memory_order_relaxed);
    atomic_init(&process->thread_count, 0);
    atomic_init(&process->state, PROCESS_LOADING);
    if (!vmm_space_create_user(&process->address_space)) {
        kfree(process);
        return NULL;
    }
    return process;
}

bool process_elf_selftest(void) {
    enum { IMAGE_SIZE = 0x240 };
    uint8_t *image = kalloc(IMAGE_SIZE);
    if (!image) return false;
    memset(image, 0, IMAGE_SIZE);

    struct elf64_ehdr *eh = (void *)image;
    static const unsigned char magic[7] = { 0x7f, 'E', 'L', 'F', 2, 1, 1 };
    memcpy(eh->ident, magic, sizeof(magic));
    eh->type = ELF_ET_EXEC;
    eh->machine = ELF_EM_X86_64;
    eh->version = 1;
    eh->entry = 0x400100;
    eh->phoff = sizeof(*eh);
    eh->ehsize = sizeof(*eh);
    eh->phentsize = sizeof(struct elf64_phdr);
    eh->phnum = 2;

    struct elf64_phdr *ph = (void *)(image + eh->phoff);
    ph[0] = (struct elf64_phdr) {
        .type = ELF_PT_LOAD, .flags = ELF_PF_X, .offset = 0x100,
        .vaddr = 0x400100, .filesz = 8, .memsz = 0x100, .align = 1,
    };
    ph[1] = (struct elf64_phdr) {
        .type = ELF_PT_LOAD, .flags = 0, .offset = 0x180,
        .vaddr = 0x400800, .filesz = 8, .memsz = 0x100, .align = 1,
    };
    static const uint8_t first_bytes[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    static const uint8_t second_bytes[8] = { 9, 10, 11, 12, 13, 14, 15, 16 };
    memcpy(image + ph[0].offset, first_bytes, sizeof(first_bytes));
    memcpy(image + ph[1].offset, second_bytes, sizeof(second_bytes));

    bool ok = false;
    struct process *process = loader_test_process();
    if (!process) goto out;
    if (!load_elf(process, image, IMAGE_SIZE)) {
        process_destroy(process);
        goto out;
    }

    uint64_t first_phys, second_phys, first_flags, second_flags;
    uint8_t first_read[8], second_read[8];
    bool shared_page =
        vmm_space_translate(&process->address_space, ph[0].vaddr,
                            &first_phys, &first_flags) &&
        vmm_space_translate(&process->address_space, ph[1].vaddr,
                            &second_phys, &second_flags) &&
        ALIGN_DOWN(first_phys, PAGE_SIZE) == ALIGN_DOWN(second_phys, PAGE_SIZE);
    bool permissions = shared_page &&
        (first_flags & VMM_USER) && !(first_flags & VMM_WRITE) &&
        !(first_flags & VMM_NX) && (second_flags & VMM_USER) &&
        !(second_flags & VMM_WRITE) && !(second_flags & VMM_NX);
    bool contents = process_copy_from_user(process, first_read, ph[0].vaddr,
                                           sizeof(first_read)) &&
                    process_copy_from_user(process, second_read, ph[1].vaddr,
                                           sizeof(second_read)) &&
                    memcmp(first_read, first_bytes, sizeof(first_read)) == 0 &&
                    memcmp(second_read, second_bytes, sizeof(second_read)) == 0;
    process_destroy(process);

    /* The same overlap must still fail if merged leaf permissions would become
     * writable+executable. */
    ph[1].flags = ELF_PF_W;
    process = loader_test_process();
    if (!process) goto out;
    bool wx_rejected = !load_elf(process, image, IMAGE_SIZE);
    process_destroy(process);

    ok = shared_page && permissions && contents && wx_rejected;
    if (ok)
        kprintf("TEST-DIAG process.elf_overlap shared_page=ok permissions=rx "
                "wx_conflict=rejected\n");
out:
    kfree(image);
    return ok;
}

struct process *process_load_elf(const char *name, const uint8_t *image, size_t image_size) {
    if (!name || !image || image_size == 0) return NULL;
    struct process *process = kalloc(sizeof(*process));
    if (!process) return NULL;
    memset(process, 0, sizeof(*process));
    atomic_flag_clear_explicit(&process->files_lock.flag, memory_order_relaxed);
    atomic_flag_clear_explicit(&process->vm_lock.flag, memory_order_relaxed);
    process->id = atomic_fetch_add_explicit(&next_pid, 1, memory_order_relaxed);
    process->name = name;
    process->termination_reason = PROCESS_TERM_NONE;
    atomic_init(&process->thread_count, 0);
    atomic_init(&process->state, PROCESS_LOADING);
    if (!vmm_space_create_user(&process->address_space)) {
        kfree(process);
        return NULL;
    }
    if (!load_elf(process, image, image_size)) {
        process_destroy(process);
        return NULL;
    }
    uintptr_t stack_bottom = USER_STACK_TOP - USER_STACK_PAGES * PAGE_SIZE;
    for (uintptr_t page = stack_bottom; page < USER_STACK_TOP; page += PAGE_SIZE) {
        if (!map_owned_page(process, page, VMM_WRITE | VMM_NX,
                            PROCESS_MAPPING_STACK)) {
            process_destroy(process);
            return NULL;
        }
    }
    process->user_stack = USER_STACK_TOP - 16;
    atomic_store_explicit(&process->state, PROCESS_RUNNABLE, memory_order_release);
    KINFO("process", "ELF64 %s pid=%llu entry=%llx stack=%llx image=%llu bytes",
          name, (unsigned long long)process->id, (unsigned long long)process->entry,
          (unsigned long long)process->user_stack, (unsigned long long)image_size);
    return process;
}

void process_record_exit(struct process *process, int64_t status) {
    if (!process) return;
    display_process_cleanup(process);
    input_process_cleanup(process);
    process->exit_status = status;
    process->termination_reason = PROCESS_TERM_EXIT;
    atomic_store_explicit(&process->state, PROCESS_EXITED, memory_order_release);
}

void process_record_fault(struct process *process, const struct process_fault *fault) {
    if (!process || !fault) return;
    display_process_cleanup(process);
    input_process_cleanup(process);
    process->fault = *fault;
    process->termination_reason = PROCESS_TERM_FAULT;
    atomic_store_explicit(&process->state, PROCESS_FAULTED, memory_order_release);
}

bool process_copy_from_user(struct process *process, void *dst,
                            uintptr_t user_src, size_t length) {
    if (!process || user_src >= VMM_USER_TOP || length > VMM_USER_TOP - user_src)
        return false;
    uint8_t *out = dst;
    while (length) {
        uint64_t phys, flags;
        if (!vmm_space_translate(&process->address_space, user_src, &phys, &flags) ||
            !(flags & VMM_USER))
            return false;
        size_t chunk = PAGE_SIZE - (user_src & (PAGE_SIZE - 1));
        if (chunk > length) chunk = length;
        memcpy(out, phys_to_hhdm(phys), chunk);
        out += chunk;
        user_src += chunk;
        length -= chunk;
    }
    return true;
}

bool process_copy_to_user(struct process *process, uintptr_t user_dst,
                          const void *src, size_t length) {
    if (!process || user_dst >= VMM_USER_TOP || length > VMM_USER_TOP - user_dst)
        return false;
    const uint8_t *in = src;
    while (length) {
        uint64_t phys, flags;
        if (!vmm_space_translate(&process->address_space, user_dst, &phys, &flags) ||
            (flags & (VMM_USER | VMM_WRITE)) != (VMM_USER | VMM_WRITE))
            return false;
        size_t chunk = PAGE_SIZE - (user_dst & (PAGE_SIZE - 1));
        if (chunk > length) chunk = length;
        memcpy(phys_to_hhdm(phys), in, chunk);
        in += chunk;
        user_dst += chunk;
        length -= chunk;
    }
    return true;
}

bool process_user_range_readable(struct process *process, uintptr_t user_src,
                                 size_t length) {
    if (!process || user_src >= VMM_USER_TOP ||
        length > VMM_USER_TOP - user_src)
        return false;
    while (length) {
        uint64_t phys, flags;
        if (!vmm_space_translate(&process->address_space, user_src,
                                 &phys, &flags) || !(flags & VMM_USER))
            return false;
        size_t chunk = PAGE_SIZE - (user_src & (PAGE_SIZE - 1));
        if (chunk > length) chunk = length;
        user_src += chunk;
        length -= chunk;
    }
    return true;
}

bool process_user_range_writable(struct process *process, uintptr_t user_dst,
                                 size_t length) {
    if (!process || user_dst >= VMM_USER_TOP ||
        length > VMM_USER_TOP - user_dst)
        return false;
    while (length) {
        uint64_t phys, flags;
        if (!vmm_space_translate(&process->address_space, user_dst,
                                 &phys, &flags) ||
            (flags & (VMM_USER | VMM_WRITE)) != (VMM_USER | VMM_WRITE))
            return false;
        size_t chunk = PAGE_SIZE - (user_dst & (PAGE_SIZE - 1));
        if (chunk > length) chunk = length;
        user_dst += chunk;
        length -= chunk;
    }
    return true;
}

bool process_user_copy_selftest(void) {
    struct process *process = loader_test_process();
    if (!process) return false;
    uintptr_t base = 0x500000;
    bool mapped = map_owned_page(process, base, VMM_WRITE | VMM_NX,
                                 PROCESS_MAPPING_IMAGE) &&
                  map_owned_page(process, base + PAGE_SIZE,
                                 VMM_WRITE | VMM_NX,
                                 PROCESS_MAPPING_IMAGE);
    bool ok = mapped &&
        process_user_range_writable(process, base + PAGE_SIZE - 8, 16) &&
        !process_user_range_writable(process, base + 2 * PAGE_SIZE - 8, 16) &&
        !process_user_range_writable(process, VMM_USER_TOP - 4, 8) &&
        !process_user_range_writable(NULL, base, 1);
    process_destroy(process);
    if (ok)
        kprintf("TEST-DIAG process.user_copy writable=ok cross_page=ok "
                "unmapped=rejected overflow=rejected\n");
    return ok;
}

static uintptr_t vm_slot_base(size_t slot) {
    return USER_VM_ARENA_BASE + slot * USER_VM_SLOT_BYTES;
}

static bool vm_range_unmapped(struct process *process, uintptr_t base,
                              size_t pages) {
    uint64_t phys;
    for (size_t page = 0; page < pages; page++)
        if (vmm_space_translate(&process->address_space,
                                base + page * PAGE_SIZE, &phys, NULL))
            return false;
    return true;
}

int64_t process_vm_alloc(struct process *process, size_t pages,
                         uint64_t flags) {
    if (!process || flags != 0 || pages == 0 ||
        pages > MANSON_PROCESS_VM_MAX_REGION_PAGES)
        return -22;

    spin_lock(&process->vm_lock);
    if (process->anonymous_pages > MANSON_PROCESS_VM_MAX_TOTAL_PAGES)
        panic("anonymous VM page accounting corrupted pid=%llu pages=%u",
              (unsigned long long)process->id, process->anonymous_pages);
    if (pages > MANSON_PROCESS_VM_MAX_TOTAL_PAGES - process->anonymous_pages) {
        spin_unlock(&process->vm_lock);
        return -12;
    }

    size_t selected = MANSON_PROCESS_MAX_VM_REGIONS;
    bool free_slot = false;
    for (size_t slot = 0; slot < MANSON_PROCESS_MAX_VM_REGIONS; slot++) {
        if (process->vm_regions[slot].active) continue;
        free_slot = true;
        if (vm_range_unmapped(process, vm_slot_base(slot), pages)) {
            selected = slot;
            break;
        }
    }
    if (selected == MANSON_PROCESS_MAX_VM_REGIONS) {
        spin_unlock(&process->vm_lock);
        return free_slot ? -12 : -28;
    }

    uintptr_t base = vm_slot_base(selected);
    size_t mapped = 0;
    while (mapped < pages &&
           map_owned_page(process, base + mapped * PAGE_SIZE,
                          VMM_WRITE | VMM_NX,
                          PROCESS_MAPPING_ANONYMOUS))
        mapped++;
    if (mapped != pages) {
        while (mapped) {
            mapped--;
            if (!unmap_owned_page(process, base + mapped * PAGE_SIZE,
                                  PROCESS_MAPPING_ANONYMOUS))
                panic("anonymous VM allocation rollback failed base=%llx page=%llu",
                      (unsigned long long)base,
                      (unsigned long long)mapped);
        }
        spin_unlock(&process->vm_lock);
        return -12;
    }

    process->vm_regions[selected] = (struct process_vm_region) {
        .base = base,
        .pages = (uint32_t)pages,
        .active = true,
    };
    process->anonymous_pages += (uint32_t)pages;
    spin_unlock(&process->vm_lock);
    return (int64_t)base;
}

int64_t process_vm_release(struct process *process, uintptr_t base,
                           size_t pages) {
    if (!process || !pages || pages > MANSON_PROCESS_VM_MAX_REGION_PAGES ||
        (base & (PAGE_SIZE - 1U)) != 0 || base >= VMM_USER_TOP)
        return -22;

    spin_lock(&process->vm_lock);
    struct process_vm_region *region = NULL;
    for (size_t slot = 0; slot < MANSON_PROCESS_MAX_VM_REGIONS; slot++) {
        struct process_vm_region *candidate = &process->vm_regions[slot];
        if (candidate->active && candidate->base == base &&
            candidate->pages == pages) {
            region = candidate;
            break;
        }
    }
    if (!region) {
        spin_unlock(&process->vm_lock);
        return -22;
    }

    for (size_t page = 0; page < pages; page++) {
        struct process_mapping *mapping = find_owned_mapping(
            process, base + page * PAGE_SIZE);
        if (!mapping || mapping->kind != PROCESS_MAPPING_ANONYMOUS)
            panic("anonymous VM metadata corrupted base=%llx page=%llu",
                  (unsigned long long)base, (unsigned long long)page);
    }
    for (size_t page = 0; page < pages; page++)
        if (!unmap_owned_page(process, base + page * PAGE_SIZE,
                              PROCESS_MAPPING_ANONYMOUS))
            panic("anonymous VM release failed base=%llx page=%llu",
                  (unsigned long long)base, (unsigned long long)page);

    if (process->anonymous_pages < pages)
        panic("anonymous VM page accounting underflow pid=%llu pages=%u release=%llu",
              (unsigned long long)process->id, process->anonymous_pages,
              (unsigned long long)pages);
    process->anonymous_pages -= (uint32_t)pages;
    *region = (struct process_vm_region){0};
    spin_unlock(&process->vm_lock);
    return 0;
}

bool process_vm_selftest(void) {
    struct process *process = loader_test_process();
    if (!process) return false;
    bool ok = map_owned_page(process, 0x500000, VMM_WRITE | VMM_NX,
                             PROCESS_MAPPING_IMAGE) &&
        process_vm_alloc(process, 0, 0) == -22 &&
        process_vm_alloc(process, 1, 1) == -22 &&
        process_vm_alloc(process,
                         MANSON_PROCESS_VM_MAX_REGION_PAGES + 1U, 0) == -22 &&
        process_vm_release(process, 0x500000, 1) == -22;

    int64_t first = ok ? process_vm_alloc(process, 2, 0) : -1;
    uint8_t sample[16];
    uint8_t pattern[16];
    for (size_t i = 0; i < sizeof(pattern); i++) pattern[i] = (uint8_t)(i + 1U);
    if (first < 0 ||
        !process_copy_from_user(process, sample,
                                (uintptr_t)first + PAGE_SIZE - 8U,
                                sizeof(sample)))
        ok = false;
    for (size_t i = 0; ok && i < sizeof(sample); i++)
        if (sample[i] != 0) ok = false;
    if (ok && (!process_copy_to_user(process,
                                     (uintptr_t)first + PAGE_SIZE - 8U,
                                     pattern, sizeof(pattern)) ||
               !process_copy_from_user(process, sample,
                                       (uintptr_t)first + PAGE_SIZE - 8U,
                                       sizeof(sample)) ||
               memcmp(sample, pattern, sizeof(sample)) != 0 ||
               process_vm_release(process, (uintptr_t)first, 1) != -22 ||
               process_vm_release(process, (uintptr_t)first + PAGE_SIZE, 1) !=
                   -22 ||
               process_vm_release(process, (uintptr_t)first, 2) != 0))
        ok = false;

    uint64_t phys;
    if (ok && (vmm_space_translate(&process->address_space, (uintptr_t)first,
                                   &phys, NULL) ||
               vmm_space_translate(&process->address_space,
                                   (uintptr_t)first + PAGE_SIZE, &phys, NULL)))
        ok = false;

    int64_t reused = ok ? process_vm_alloc(process, 2, 0) : -1;
    if (reused < 0 || reused != first ||
        !process_copy_from_user(process, sample,
                                (uintptr_t)reused + PAGE_SIZE - 8U,
                                sizeof(sample)))
        ok = false;
    for (size_t i = 0; ok && i < sizeof(sample); i++)
        if (sample[i] != 0) ok = false;
    if (reused >= 0 && process_vm_release(process, (uintptr_t)reused, 2) != 0)
        ok = false;

    int64_t regions[MANSON_PROCESS_MAX_VM_REGIONS];
    for (size_t slot = 0; slot < ARRAY_LEN(regions); slot++) {
        regions[slot] = process_vm_alloc(process, 1, 0);
        if (regions[slot] < 0) ok = false;
    }
    if (process_vm_alloc(process, 1, 0) != -28) ok = false;
    for (size_t slot = 0; slot < ARRAY_LEN(regions); slot++)
        if (regions[slot] >= 0 &&
            process_vm_release(process, (uintptr_t)regions[slot], 1) != 0)
            ok = false;

    /* Leave one LIVE region to exercise process-owned exit cleanup. */
    if (process_vm_alloc(process, 1, 0) < 0) ok = false;
    process_destroy(process);
    if (ok)
        kprintf("TEST-DIAG process.vm anonymous=rw-nx zero=ok exact_release=ok "
                "reuse=ok regions=%u exit_cleanup=ok\n",
                MANSON_PROCESS_MAX_VM_REGIONS);
    return ok;
}

int64_t process_file_open(struct process *process, const char *path) {
    if (!process || !path) return -22;
    struct vfs_open_file file = {0};
    if (!vfs_open_file(path, &file)) return -2;

    spin_lock(&process->files_lock);
    for (int64_t fd = 3; fd < MANSON_PROCESS_MAX_FILES; fd++) {
        if (process->files[fd].open) continue;
        process->files[fd] = (struct process_fd) {
            .file = file,
            .offset = 0,
            .open = true,
        };
        file = (struct vfs_open_file){0};
        spin_unlock(&process->files_lock);
        return fd;
    }
    spin_unlock(&process->files_lock);
    if (!vfs_close_file(&file))
        panic("failed to release VFS file after fd exhaustion");
    return -24;
}

int64_t process_file_read(struct process *process, int64_t fd,
                          uintptr_t user_dst, size_t length) {
    if (!process) return -22;
    if (fd < 3 || fd >= MANSON_PROCESS_MAX_FILES) return -9;
    if (length > PAGE_SIZE) return -22;

    spin_lock(&process->files_lock);
    struct process_fd *file = &process->files[fd];
    if (!file->open) {
        spin_unlock(&process->files_lock);
        return -9;
    }
    if (file->io_busy) {
        spin_unlock(&process->files_lock);
        return -16;
    }
    if (file->offset > file->file.size) {
        spin_unlock(&process->files_lock);
        return -5;
    }
    size_t start_offset = file->offset;
    size_t remaining = file->file.size - start_offset;
    size_t count = length < remaining ? length : remaining;
    file->io_busy = true;
    spin_unlock(&process->files_lock);

    size_t copied = 0;
    int64_t result = 0;
    uint8_t buffer[PROCESS_FILE_IO_STAGE_BYTES];
    while (copied < count) {
        size_t chunk = count - copied;
        if (chunk > sizeof(buffer)) chunk = sizeof(buffer);
        int64_t got = vfs_read_file(&file->file, start_offset + copied,
                                    buffer, chunk);
        if (got < 0) {
            result = copied ? (int64_t)copied : got;
            break;
        }
        if (got == 0 || (size_t)got > chunk) {
            result = copied ? (int64_t)copied : -5;
            break;
        }
        if (!process_copy_to_user(process, user_dst + copied,
                                  buffer, (size_t)got)) {
            result = copied ? (int64_t)copied : -14;
            break;
        }
        copied += (size_t)got;
        result = (int64_t)copied;
    }

    spin_lock(&process->files_lock);
    file = &process->files[fd];
    if (!file->open || !file->io_busy || file->offset != start_offset ||
        copied > file->file.size - file->offset)
        panic("process fd read ownership corrupted pid=%llu fd=%lld",
              (unsigned long long)process->id, (long long)fd);
    file->offset += copied;
    file->io_busy = false;
    spin_unlock(&process->files_lock);
    return result;
}

int64_t process_file_size(struct process *process, int64_t fd) {
    if (!process) return -22;
    if (fd < 3 || fd >= MANSON_PROCESS_MAX_FILES) return -9;

    spin_lock(&process->files_lock);
    struct process_fd *file = &process->files[fd];
    if (!file->open) {
        spin_unlock(&process->files_lock);
        return -9;
    }
    if (file->io_busy) {
        spin_unlock(&process->files_lock);
        return -16;
    }
    size_t size = file->file.size;
    spin_unlock(&process->files_lock);
    if (size > (size_t)INT64_MAX) return -75;
    return (int64_t)size;
}

int64_t process_file_read_at(struct process *process, int64_t fd,
                             uintptr_t user_dst, size_t length,
                             uint64_t offset) {
    if (!process) return -22;
    if (fd < 3 || fd >= MANSON_PROCESS_MAX_FILES) return -9;
    if (length > PAGE_SIZE) return -22;

    spin_lock(&process->files_lock);
    struct process_fd *file = &process->files[fd];
    if (!file->open) {
        spin_unlock(&process->files_lock);
        return -9;
    }
    if (file->io_busy) {
        spin_unlock(&process->files_lock);
        return -16;
    }
    if (!length || offset >= file->file.size) {
        spin_unlock(&process->files_lock);
        return 0;
    }
    size_t remaining = file->file.size - (size_t)offset;
    size_t count = length < remaining ? length : remaining;
    size_t sequential_offset = file->offset;
    file->io_busy = true;
    spin_unlock(&process->files_lock);

    size_t copied = 0;
    int64_t result = 0;
    if (!process_user_range_writable(process, user_dst, count)) {
        result = -14;
        goto out;
    }

    uint8_t buffer[PROCESS_FILE_IO_STAGE_BYTES];
    while (copied < count) {
        size_t chunk = count - copied;
        if (chunk > sizeof(buffer)) chunk = sizeof(buffer);
        int64_t got = vfs_read_file(&file->file, offset + copied,
                                    buffer, chunk);
        if (got < 0) {
            result = copied ? (int64_t)copied : got;
            break;
        }
        if (got == 0 || (size_t)got > chunk) {
            result = copied ? (int64_t)copied : -5;
            break;
        }
        if (!process_copy_to_user(process, user_dst + copied,
                                  buffer, (size_t)got))
            panic("validated read-at user range changed pid=%llu fd=%lld",
                  (unsigned long long)process->id, (long long)fd);
        copied += (size_t)got;
        result = (int64_t)copied;
    }

out:
    spin_lock(&process->files_lock);
    file = &process->files[fd];
    if (!file->open || !file->io_busy || file->offset != sequential_offset)
        panic("process fd read-at ownership corrupted pid=%llu fd=%lld",
              (unsigned long long)process->id, (long long)fd);
    file->io_busy = false;
    spin_unlock(&process->files_lock);
    return result;
}

int64_t process_file_write(struct process *process, int64_t fd,
                           uintptr_t user_src, size_t length) {
    if (!process) return -22;
    if (fd < 3 || fd >= MANSON_PROCESS_MAX_FILES) return -9;
    if (length > PAGE_SIZE) return -22;
    if (!length) return 0;

    spin_lock(&process->files_lock);
    struct process_fd *file = &process->files[fd];
    if (!file->open) {
        spin_unlock(&process->files_lock);
        return -9;
    }
    if (file->io_busy) {
        spin_unlock(&process->files_lock);
        return -16;
    }
    if (file->offset > file->file.size) {
        spin_unlock(&process->files_lock);
        return -5;
    }
    size_t start_offset = file->offset;
    file->io_busy = true;
    spin_unlock(&process->files_lock);

    size_t copied = 0;
    int64_t result = 0;
    uint8_t buffer[PROCESS_FILE_IO_STAGE_BYTES];
    while (copied < length) {
        size_t chunk = length - copied;
        if (chunk > sizeof(buffer)) chunk = sizeof(buffer);
        if (!process_copy_from_user(process, buffer, user_src + copied, chunk)) {
            result = copied ? (int64_t)copied : -14;
            break;
        }
        int64_t wrote = vfs_write_file(&file->file, start_offset + copied,
                                       buffer, chunk);
        if (wrote < 0) {
            result = copied ? (int64_t)copied : wrote;
            break;
        }
        if (wrote == 0 || (size_t)wrote > chunk) {
            result = copied ? (int64_t)copied : -5;
            break;
        }
        copied += (size_t)wrote;
        result = (int64_t)copied;
    }

    bool durable = copied == 0 || vfs_flush_file(&file->file);
    if (!durable) result = -5;

    spin_lock(&process->files_lock);
    file = &process->files[fd];
    if (!file->open || !file->io_busy || file->offset != start_offset)
        panic("process fd write ownership corrupted pid=%llu fd=%lld",
              (unsigned long long)process->id, (long long)fd);
    if (durable) file->offset += copied;
    file->io_busy = false;
    spin_unlock(&process->files_lock);
    return result;
}

int64_t process_file_close(struct process *process, int64_t fd) {
    if (!process) return -22;
    if (fd < 3 || fd >= MANSON_PROCESS_MAX_FILES) return -9;

    spin_lock(&process->files_lock);
    if (!process->files[fd].open) {
        spin_unlock(&process->files_lock);
        return -9;
    }
    if (process->files[fd].io_busy) {
        spin_unlock(&process->files_lock);
        return -16;
    }
    if (!vfs_close_file(&process->files[fd].file)) {
        spin_unlock(&process->files_lock);
        return -5;
    }
    process->files[fd] = (struct process_fd){0};
    spin_unlock(&process->files_lock);
    return 0;
}

bool process_file_random_access_selftest(void) {
    struct process *process = loader_test_process();
    if (!process) return false;
    uintptr_t user = 0x500000;
    int64_t fd = -1;
    bool ok = map_owned_page(process, user, VMM_WRITE | VMM_NX,
                             PROCESS_MAPPING_IMAGE);
    if (!ok) goto out;

    fd = process_file_open(process, "/bin/hello");
    if (fd < 3) {
        ok = false;
        goto out;
    }
    int64_t size = process_file_size(process, fd);
    uint8_t header[7];
    ok = size > (int64_t)sizeof(header) &&
         process_file_read_at(process, fd, user, 3, 4) == 3 &&
         process_copy_from_user(process, header + 4, user, 3) &&
         header[4] == 2 && header[5] == 1 && header[6] == 1 &&
         process_file_read_at(process, fd, user, 4, 0) == 4 &&
         process_copy_from_user(process, header, user, 4) &&
         header[0] == 0x7f && header[1] == 'E' && header[2] == 'L' &&
         header[3] == 'F' &&
         process_file_read_at(process, fd, VMM_USER_TOP - 2, 4, 0) == -14 &&
         process_file_read(process, fd, user, sizeof(header)) ==
             (int64_t)sizeof(header) &&
         process_copy_from_user(process, header, user, sizeof(header)) &&
         header[0] == 0x7f && header[1] == 'E' && header[2] == 'L' &&
         header[3] == 'F' && header[4] == 2 && header[5] == 1 &&
         header[6] == 1 && process_file_size(process, 2) == -9;

out:
    if (fd >= 3 && process_file_close(process, fd) != 0) ok = false;
    process_destroy(process);
    if (ok)
        kprintf("TEST-DIAG process.file_random_access size=ok read_at=ok "
                "cursor=preserved user_range=checked\n");
    return ok;
}

int64_t process_spawn(struct process *parent, const char *path, uint32_t cpu) {
    if (!parent || !path) return -22;
    struct vfs_file file;
    if (!vfs_lookup(path, &file)) return -2;

    struct process *child = process_load_elf(file.path, file.data, file.size);
    if (!child) return -8;
    if (!reserve_child_wait(parent->id, child->id)) {
        process_destroy(child);
        return -11;
    }

    uint64_t child_pid = child->id;
    if (!uthread_create(child, cpu, BIT(cpu), 16, LATENCY_INTERACTIVE)) {
        cancel_child_wait(parent->id, child_pid);
        process_destroy(child);
        return -12;
    }
    KINFO("process", "pid=%llu spawned child=%llu path=/%s cpu=%u",
          (unsigned long long)parent->id, (unsigned long long)child_pid,
          file.path, cpu);
    return (int64_t)child_pid;
}

void process_publish_termination(struct process *process) {
    if (!process) return;
    int64_t status;
    if (process->termination_reason == PROCESS_TERM_EXIT)
        status = process->exit_status;
    else if (process->termination_reason == PROCESS_TERM_FAULT)
        status = -256 - (int64_t)process->fault.vector;
    else
        return;

    struct thread *waiter = NULL;
    spin_lock(&child_wait_lock);
    for (size_t i = 0; i < ARRAY_LEN(child_waits); i++) {
        struct child_wait_event *event = &child_waits[i];
        if (!event->used || event->child_pid != process->id) continue;
        if (!event->ready) {
            event->status = status;
            event->ready = true;
            waiter = event->waiter;
            event->waiter = NULL;
        }
        break;
    }
    if (waiter) sched_unpark(waiter);
    spin_unlock(&child_wait_lock);
}

int64_t process_wait_child(struct process *parent, uint64_t child_pid,
                           uintptr_t user_status) {
    if (!parent || child_pid == 0) return -22;
    struct thread *current = sched_current();
    if (!current || current->process != parent) return -22;
    bool blocked = false;

    for (;;) {
        spin_lock(&child_wait_lock);
        struct child_wait_event *event = find_child_wait(parent->id, child_pid);
        if (!event) {
            spin_unlock(&child_wait_lock);
            return -10;
        }
        if (event->ready) {
            int64_t status = event->status;
            if (user_status &&
                !process_copy_to_user(parent, user_status, &status, sizeof(status))) {
                spin_unlock(&child_wait_lock);
                return -14;
            }
            *event = (struct child_wait_event) {0};
            spin_unlock(&child_wait_lock);
            KINFO("process", "pid=%llu wait child=%llu status=%lld blocked=%u",
                  (unsigned long long)parent->id,
                  (unsigned long long)child_pid, (long long)status, blocked);
            return (int64_t)child_pid;
        }
        if (event->waiter && event->waiter != current) {
            spin_unlock(&child_wait_lock);
            return -16;
        }

        event->waiter = current;
        spin_unlock(&child_wait_lock);
        blocked = true;
        sched_park_current();
    }
}

void process_destroy(struct process *process) {
    if (!process) return;
    uint32_t threads = atomic_load_explicit(&process->thread_count, memory_order_acquire);
    if (threads != 0)
        panic("destroying process pid=%llu with %u owned threads",
              (unsigned long long)process->id, threads);
    uint64_t active = atomic_load_explicit(&process->address_space.active_cpus,
                                           memory_order_acquire);
    if (active != 0)
        panic("destroying process pid=%llu with active cpu mask=%llx",
              (unsigned long long)process->id, (unsigned long long)active);
    uint32_t region_pages = 0;
    for (size_t slot = 0; slot < MANSON_PROCESS_MAX_VM_REGIONS; slot++)
        if (process->vm_regions[slot].active)
            region_pages += process->vm_regions[slot].pages;
    uint32_t mapped_anonymous_pages = 0;
    for (struct process_mapping *entry = process->mappings; entry;
         entry = entry->next)
        if (entry->kind == PROCESS_MAPPING_ANONYMOUS)
            mapped_anonymous_pages++;
    if (region_pages != process->anonymous_pages ||
        mapped_anonymous_pages != process->anonymous_pages)
        panic("destroying process pid=%llu with corrupt anonymous VM metadata "
              "regions=%u mappings=%u owned=%u",
              (unsigned long long)process->id, region_pages,
              mapped_anonymous_pages, process->anonymous_pages);
    display_process_cleanup(process);
    input_process_cleanup(process);
    forget_parent_waits(process->id);
    for (size_t fd = 3; fd < MANSON_PROCESS_MAX_FILES; fd++) {
        if (!process->files[fd].open) continue;
        if (process->files[fd].io_busy)
            panic("destroying process pid=%llu with busy fd=%llu",
                  (unsigned long long)process->id,
                  (unsigned long long)fd);
        if (!vfs_close_file(&process->files[fd].file))
            panic("destroying process pid=%llu with invalid fd=%llu",
                  (unsigned long long)process->id,
                  (unsigned long long)fd);
        process->files[fd] = (struct process_fd){0};
    }
    struct process_mapping *mapping = process->mappings;
    while (mapping) {
        struct process_mapping *next = mapping->next;
        vmm_space_unmap(&process->address_space, mapping->virt);
        pmm_free_page(mapping->phys);
        kfree(mapping);
        mapping = next;
    }
    vmm_space_destroy(&process->address_space);
    kfree(process);
}
