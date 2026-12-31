#include <manson/vmm.h>
#include <manson/io.h>
#include <manson/boot.h>
#include <manson/pmm.h>
#include <manson/string.h>
#include <manson/spinlock.h>
#include <manson/log.h>
#include <manson/interrupt.h>
#include <manson/cpu.h>
#include <manson/apic.h>

#define ADDR_MASK 0x000ffffffffff000ULL
static struct vmm_space kernel_space;

/* One synchronous request may be in flight at a time.  The custom lock wait
 * services a pending local request explicitly, so two CPUs entering VMM code
 * with IRQs disabled cannot deadlock while contending on this serializer. */
static atomic_flag tlb_shootdown_lock = ATOMIC_FLAG_INIT;
static _Atomic uint64_t tlb_shootdown_pending;
static _Atomic uintptr_t tlb_shootdown_addr;


static void tlb_shootdown_service_local(void) {
    uint32_t id = cpu_id();
    uint64_t bit = BIT(id);
    uint64_t pending = atomic_load_explicit(&tlb_shootdown_pending,
                                            memory_order_acquire);
    if (!(pending & bit)) return;

    uintptr_t addr = atomic_load_explicit(&tlb_shootdown_addr,
                                          memory_order_relaxed);
    invlpg(addr);
    atomic_fetch_and_explicit(&tlb_shootdown_pending, ~bit,
                              memory_order_release);
}

void vmm_tlb_shootdown_interrupt(void) {
    tlb_shootdown_service_local();
}

static void tlb_shootdown_lock_acquire(void) {
    while (atomic_flag_test_and_set_explicit(&tlb_shootdown_lock,
                                              memory_order_acquire)) {
        tlb_shootdown_service_local();
        cpu_pause();
    }
}

static void tlb_shootdown(struct vmm_space *space, uintptr_t virt) {
    uint32_t self = cpu_id();
    uint64_t self_bit = BIT(self);
    uint64_t targets = atomic_load_explicit(&space->active_cpus,
                                            memory_order_acquire);
    bool local = (targets & self_bit) != 0;
    targets &= ~self_bit;

    /* Ignore CPUs that have not published a usable local interrupt/APIC
     * runtime yet.  Runtime address-space changes begin only after SMP start,
     * so this is primarily an early-boot guard for kernel-space mappings. */
    uint64_t remote = 0;
    for (uint32_t id = 0; id < g_cpu_count; id++)
        if ((targets & BIT(id)) && cpu_is_ready(id)) remote |= BIT(id);

    if (!remote) {
        if (local) invlpg(virt);
        return;
    }

    tlb_shootdown_lock_acquire();
    atomic_store_explicit(&tlb_shootdown_addr, virt, memory_order_relaxed);
    atomic_store_explicit(&tlb_shootdown_pending, remote, memory_order_release);

    if (local) invlpg(virt);
    for (uint32_t id = 0; id < g_cpu_count; id++)
        if (remote & BIT(id))
            apic_send_ipi(g_cpus[id].lapic_id, VMM_TLB_SHOOTDOWN_VECTOR);

    while (atomic_load_explicit(&tlb_shootdown_pending,
                                memory_order_acquire) != 0) {
        /* A stale IPI is harmless: servicing the currently published request
         * is sufficient.  Polling here also handles nested contention with
         * IRQs disabled on the initiating CPU. */
        tlb_shootdown_service_local();
        cpu_pause();
    }
    atomic_flag_clear_explicit(&tlb_shootdown_lock, memory_order_release);
}

static uint64_t *table_from_entry(uint64_t entry) {
    return phys_to_hhdm(entry & ADDR_MASK);
}

static uint64_t *next_table(uint64_t *table, size_t index, bool create,
                            bool user) {
    uint64_t entry = table[index];
    if (entry & VMM_PRESENT) {
        if (entry & VMM_HUGE) return NULL;
        if (user && !(entry & VMM_USER)) table[index] = entry | VMM_USER;
        return table_from_entry(entry);
    }
    if (!create) return NULL;
    uint64_t phys = pmm_alloc_page();
    if (!phys) return NULL;
    uint64_t *next = phys_to_hhdm(phys);
    memset(next, 0, PAGE_SIZE);
    table[index] = phys | VMM_PRESENT | VMM_WRITE | (user ? VMM_USER : 0);
    return next;
}

void vmm_init(void) {
    kernel_space = (struct vmm_space) {
        .root_phys = read_cr3() & ADDR_MASK,
        .owns_root = false,
    };
    atomic_flag_clear_explicit(&kernel_space.lock.flag, memory_order_relaxed);
    atomic_init(&kernel_space.active_cpus, 1);
    KINFO("vmm", "adopted Limine CR3=%llx; boot tables retained, new tables kernel-owned",
          (unsigned long long)kernel_space.root_phys);
}

struct vmm_space *vmm_kernel_space(void) { return &kernel_space; }

bool vmm_space_create_user(struct vmm_space *space) {
    if (!space) return false;
    uint64_t root = pmm_alloc_page();
    if (!root) return false;
    uint64_t *dst = phys_to_hhdm(root);
    uint64_t *src = phys_to_hhdm(kernel_space.root_phys);
    memset(dst, 0, PAGE_SIZE);
    /* The lower canonical half starts empty. Kernel/HHDM entries stay U/S=0. */
    for (size_t i = 256; i < 512; i++) dst[i] = src[i] & ~VMM_USER;
    *space = (struct vmm_space) { .root_phys = root, .owns_root = true };
    atomic_flag_clear_explicit(&space->lock.flag, memory_order_relaxed);
    atomic_init(&space->active_cpus, 0);
    return true;
}

static void free_user_level(uint64_t phys, unsigned level) {
    uint64_t *table = phys_to_hhdm(phys);
    if (level > 1) {
        for (size_t i = 0; i < 512; i++) {
            uint64_t entry = table[i];
            if (!(entry & VMM_PRESENT) || (entry & VMM_HUGE)) continue;
            free_user_level(entry & ADDR_MASK, level - 1);
        }
    }
    pmm_free_page(phys);
}

void vmm_space_destroy(struct vmm_space *space) {
    if (!space || !space->owns_root || !space->root_phys) return;
    if (atomic_load_explicit(&space->active_cpus, memory_order_acquire) != 0)
        panic("destroying active address space root=%llx",
              (unsigned long long)space->root_phys);
    uint64_t *pml4 = phys_to_hhdm(space->root_phys);
    for (size_t i = 0; i < 256; i++) {
        uint64_t entry = pml4[i];
        if (!(entry & VMM_PRESENT)) continue;
        free_user_level(entry & ADDR_MASK, 3);
    }
    pmm_free_page(space->root_phys);
    space->root_phys = 0;
    space->owns_root = false;
}

void vmm_space_activate(struct vmm_space *space) {
    if (space && (read_cr3() & ADDR_MASK) != space->root_phys)
        write_cr3(space->root_phys);
}

static bool current_space(const struct vmm_space *space) {
    return (read_cr3() & ADDR_MASK) == space->root_phys;
}

bool vmm_space_map4k(struct vmm_space *space, uintptr_t virt, uint64_t phys,
                     uint64_t flags) {
    if (!space) return false;
    if ((virt | phys) & (PAGE_SIZE - 1)) return false;
    bool user = (flags & VMM_USER) != 0;
    if (user && virt >= VMM_USER_TOP) return false;
    spin_lock(&space->lock);
    uint64_t *pml4 = phys_to_hhdm(space->root_phys);
    uint64_t *pdpt = next_table(pml4, (virt >> 39) & 0x1ff, true, user);
    uint64_t *pd = pdpt ? next_table(pdpt, (virt >> 30) & 0x1ff, true, user) : NULL;
    uint64_t *pt = pd ? next_table(pd, (virt >> 21) & 0x1ff, true, user) : NULL;
    size_t index = (virt >> 12) & 0x1ff;
    bool ok = pt && !(pt[index] & VMM_PRESENT);
    if (ok) pt[index] = (phys & ADDR_MASK) | (flags & ~VMM_HUGE) | VMM_PRESENT;
    spin_unlock(&space->lock);
    if (ok && current_space(space)) invlpg(virt);
    return ok;
}

bool vmm_space_map2m(struct vmm_space *space, uintptr_t virt, uint64_t phys,
                     uint64_t flags) {
    if (!space) return false;
    if ((virt | phys) & ((2 * MiB) - 1)) return false;
    bool user = (flags & VMM_USER) != 0;
    if (user && virt >= VMM_USER_TOP) return false;
    spin_lock(&space->lock);
    uint64_t *pml4 = phys_to_hhdm(space->root_phys);
    uint64_t *pdpt = next_table(pml4, (virt >> 39) & 0x1ff, true, user);
    uint64_t *pd = pdpt ? next_table(pdpt, (virt >> 30) & 0x1ff, true, user) : NULL;
    size_t index = (virt >> 21) & 0x1ff;
    bool ok = pd && !(pd[index] & VMM_PRESENT);
    if (ok) pd[index] = (phys & ADDR_MASK) | flags | VMM_PRESENT | VMM_HUGE;
    spin_unlock(&space->lock);
    if (ok && current_space(space)) invlpg(virt);
    return ok;
}

static uint64_t *find_leaf(struct vmm_space *space, uintptr_t virt, bool *huge) {
    uint64_t *pml4 = phys_to_hhdm(space->root_phys);
    uint64_t *pdpt = next_table(pml4, (virt >> 39) & 0x1ff, false, false);
    if (!pdpt) return NULL;
    uint64_t *pd = next_table(pdpt, (virt >> 30) & 0x1ff, false, false);
    if (!pd) return NULL;
    size_t pdi = (virt >> 21) & 0x1ff;
    if (pd[pdi] & VMM_HUGE) { *huge = true; return &pd[pdi]; }
    uint64_t *pt = next_table(pd, pdi, false, false);
    if (!pt) return NULL;
    *huge = false;
    return &pt[(virt >> 12) & 0x1ff];
}

bool vmm_space_unmap(struct vmm_space *space, uintptr_t virt) {
    if (!space) return false;
    spin_lock(&space->lock);
    bool huge = false;
    uint64_t *leaf = find_leaf(space, virt, &huge);
    bool ok = leaf && (*leaf & VMM_PRESENT);
    if (ok) *leaf = 0;
    spin_unlock(&space->lock);
    if (ok) tlb_shootdown(space, virt);
    return ok;
}

bool vmm_space_protect(struct vmm_space *space, uintptr_t virt, uint64_t flags) {
    if (!space) return false;
    spin_lock(&space->lock);
    bool huge = false;
    uint64_t *leaf = find_leaf(space, virt, &huge);
    bool ok = leaf && (*leaf & VMM_PRESENT);
    if (ok) *leaf = (*leaf & ADDR_MASK) | flags | VMM_PRESENT | (huge ? VMM_HUGE : 0);
    spin_unlock(&space->lock);
    if (ok) tlb_shootdown(space, virt);
    return ok;
}

bool vmm_space_translate(struct vmm_space *space, uintptr_t virt, uint64_t *phys,
                         uint64_t *flags) {
    if (!space || !phys) return false;
    spin_lock(&space->lock);
    bool huge = false;
    uint64_t *leaf = find_leaf(space, virt, &huge);
    bool ok = leaf && (*leaf & VMM_PRESENT);
    if (ok) {
        uint64_t page_mask = huge ? (2 * MiB - 1) : (PAGE_SIZE - 1);
        *phys = (*leaf & ADDR_MASK & ~page_mask) | (virt & page_mask);
        if (flags) *flags = *leaf & ~ADDR_MASK;
    }
    spin_unlock(&space->lock);
    return ok;
}

bool vmm_map4k(uintptr_t virt, uint64_t phys, uint64_t flags) {
    return vmm_space_map4k(&kernel_space, virt, phys, flags);
}

bool vmm_map2m(uintptr_t virt, uint64_t phys, uint64_t flags) {
    return vmm_space_map2m(&kernel_space, virt, phys, flags);
}

bool vmm_unmap(uintptr_t virt) {
    return vmm_space_unmap(&kernel_space, virt);
}

bool vmm_protect(uintptr_t virt, uint64_t flags) {
    return vmm_space_protect(&kernel_space, virt, flags);
}

bool vmm_translate(uintptr_t virt, uint64_t *phys, uint64_t *flags) {
    return vmm_space_translate(&kernel_space, virt, phys, flags);
}
