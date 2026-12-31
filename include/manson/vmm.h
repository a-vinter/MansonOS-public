#ifndef MANSON_VMM_H
#define MANSON_VMM_H

#include <manson/types.h>
#include <manson/spinlock.h>

#define VMM_PRESENT BIT(0)
#define VMM_WRITE   BIT(1)
#define VMM_USER    BIT(2)
#define VMM_PWT     BIT(3)
#define VMM_PCD     BIT(4)
#define VMM_HUGE    BIT(7)
#define VMM_GLOBAL  BIT(8)
#define VMM_NX      BIT(63)

#define VMM_USER_TOP 0x0000800000000000ULL
#define VMM_TLB_SHOOTDOWN_VECTOR 242

/*
 * One lock protects only one page-table tree. Kernel mappings use the adopted
 * Limine tree; each process owns an independent lower half and shares the
 * supervisor-only kernel higher half. pcid is reserved for the later PCID
 * allocator, and active_cpus is the basis for targeted TLB shootdowns.
 */
struct vmm_space {
    uint64_t root_phys;
    spinlock_t lock;
    _Atomic uint64_t active_cpus;
    uint16_t pcid;
    bool owns_root;
};

void vmm_init(void);
struct vmm_space *vmm_kernel_space(void);
bool vmm_space_create_user(struct vmm_space *space);
void vmm_space_destroy(struct vmm_space *space);
void vmm_space_activate(struct vmm_space *space);
void vmm_tlb_shootdown_interrupt(void);
bool vmm_space_map4k(struct vmm_space *space, uintptr_t virt, uint64_t phys,
                     uint64_t flags);
bool vmm_space_map2m(struct vmm_space *space, uintptr_t virt, uint64_t phys,
                     uint64_t flags);
bool vmm_space_unmap(struct vmm_space *space, uintptr_t virt);
bool vmm_space_protect(struct vmm_space *space, uintptr_t virt, uint64_t flags);
bool vmm_space_translate(struct vmm_space *space, uintptr_t virt, uint64_t *phys,
                         uint64_t *flags);
bool vmm_map4k(uintptr_t virt, uint64_t phys, uint64_t flags);
bool vmm_map2m(uintptr_t virt, uint64_t phys, uint64_t flags);
bool vmm_unmap(uintptr_t virt);
bool vmm_protect(uintptr_t virt, uint64_t flags);
bool vmm_translate(uintptr_t virt, uint64_t *phys, uint64_t *flags);

#endif
