#ifndef EAGLEOS_VMM_H
#define EAGLEOS_VMM_H

#include <eagleos/spinlock.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VMM_PAGE_SIZE          4096ULL
#define VMM_FLAG_PRESENT       (1ULL << 0)
#define VMM_FLAG_WRITABLE      (1ULL << 1)
#define VMM_FLAG_USER          (1ULL << 2)
#define VMM_FLAG_WRITE_THROUGH (1ULL << 3)
#define VMM_FLAG_CACHE_DISABLE (1ULL << 4)
#define VMM_FLAG_COW           (1ULL << 9)
#define VMM_FLAG_SHARED        (1ULL << 10)
#define VMM_FLAG_DEVICE        (1ULL << 11)
#define VMM_FLAG_NO_EXECUTE    (1ULL << 63)

struct vmm_address_space {
    uint64_t pml4_phys;
    spinlock_t lock;
    uint32_t refcount;
    volatile uint32_t mm_busy;
    uint64_t brk_base;
    uint64_t brk_end;
    uint64_t mmap_next;
};

bool vmm_init(uint64_t hhdm_offset);
void vmm_init_ap_pat(void);
bool vmm_is_initialized(void);

struct vmm_address_space *vmm_kernel_space(void);
bool vmm_create_address_space(struct vmm_address_space *out_space);
bool vmm_clone_address_space_cow(
    struct vmm_address_space *dst_space,
    struct vmm_address_space *src_space
);
bool vmm_handle_cow_fault(struct vmm_address_space *space, uint64_t fault_va);
bool vmm_destroy_address_space(struct vmm_address_space *space, bool free_user_pages);
void vmm_switch_address_space(const struct vmm_address_space *space);

bool vmm_map_page_in(
    struct vmm_address_space *space,
    uint64_t virt,
    uint64_t phys,
    uint64_t flags
);
bool vmm_unmap_page_in(
    struct vmm_address_space *space,
    uint64_t virt,
    uint64_t *phys_out
);
bool vmm_translate(
    struct vmm_address_space *space,
    uint64_t virt,
    uint64_t *phys_out
);

bool vmm_map_page(uint64_t virt, uint64_t phys, uint64_t flags);
bool vmm_unmap_page(uint64_t virt, uint64_t *phys_out);

void *vmm_map_physical(uint64_t phys, size_t size, uint64_t flags);
void *vmm_map_mmio(uint64_t phys, size_t size);
void *vmm_map_ro(uint64_t phys, size_t size);

bool vmm_protect_range(
    struct vmm_address_space *space,
    uint64_t virt,
    size_t len,
    bool writable,
    bool executable
);

bool vmm_check_user_range(
    struct vmm_address_space *space,
    uint64_t virt,
    size_t len,
    bool require_writable
);

uint64_t vmm_heap_base(void);
uint64_t vmm_heap_limit(void);

#endif
