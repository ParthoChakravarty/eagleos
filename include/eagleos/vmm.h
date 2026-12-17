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

#define VMM_MAX_VMAS           128U

#define VMA_PROT_READ          0x1U
#define VMA_PROT_WRITE         0x2U
#define VMA_PROT_EXEC          0x4U

#define VMA_FLAG_ANON          (1U << 0)
#define VMA_FLAG_SHARED        (1U << 1)
#define VMA_FLAG_FILE          (1U << 2)
#define VMA_FLAG_DEVICE        (1U << 3)
#define VMA_FLAG_SHM           (1U << 4)
#define VMA_FLAG_ELF           (1U << 5)
#define VMA_FLAG_STACK         (1U << 6)

struct vfs_node;

struct vmm_vma {
    bool             used;
    uint64_t         start;       /* Page-aligned inclusive start VA */
    uint64_t         end;         /* Page-aligned exclusive end VA */
    uint32_t         prot;        /* VMA_PROT_* */
    uint32_t         flags;       /* VMA_FLAG_* */
    struct vfs_node *file_node;   /* Refcounted vnode for file-backed demand paging */
    uint64_t         file_offset; /* File byte offset at `start` */
    uint64_t         file_len;    /* Valid file bytes from `start` (remainder zero-filled) */
};

struct vmm_vma_info {
    uint64_t start;
    uint64_t end;
    uint64_t file_offset;
    uint32_t prot;
    uint32_t flags;
};

struct vmm_address_space {
    uint64_t pml4_phys;
    spinlock_t lock;
    uint32_t refcount;
    volatile uint32_t mm_busy;
    uint64_t brk_base;
    uint64_t brk_end;
    uint64_t mmap_next;
    struct vmm_vma *vmas;
};

bool vmm_init(uint64_t hhdm_offset);
void vmm_init_ap_pat(void);
bool vmm_is_initialized(void);

struct vmm_address_space *vmm_kernel_space(void);
void vmm_mm_lock(struct vmm_address_space *space);
void vmm_mm_unlock(struct vmm_address_space *space);

bool vmm_create_address_space(struct vmm_address_space *out_space);
bool vmm_clone_address_space_cow(
    struct vmm_address_space *dst_space,
    struct vmm_address_space *src_space
);
bool vmm_handle_cow_fault(struct vmm_address_space *space, uint64_t fault_va);
bool vmm_handle_page_fault(
    struct vmm_address_space *space,
    uint64_t fault_va,
    bool is_present,
    bool is_write,
    bool is_exec
);
bool vmm_destroy_address_space(struct vmm_address_space *space, bool free_user_pages);
void vmm_switch_address_space(const struct vmm_address_space *space);

/* VMA management (caller holds vmm_mm_lock(space) except vmm_vma_snapshot) */
bool vmm_vma_add_locked(
    struct vmm_address_space *space,
    uint64_t start,
    uint64_t end,
    uint32_t prot,
    uint32_t flags,
    struct vfs_node *file_node,
    uint64_t file_offset,
    uint64_t file_len
);
void vmm_vma_remove_range_locked(struct vmm_address_space *space, uint64_t start, uint64_t end);
bool vmm_vma_protect_range_locked(struct vmm_address_space *space, uint64_t start, uint64_t end, uint32_t new_prot);
size_t vmm_vma_snapshot(struct vmm_address_space *space, struct vmm_vma_info *out, size_t max_entries);
uint64_t vmm_demand_fault_count(void);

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
    bool readable,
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
