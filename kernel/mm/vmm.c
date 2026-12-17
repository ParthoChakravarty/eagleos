#include <eagleos/vmm.h>
#include <eagleos/heap.h>
#include <eagleos/sched.h>
#include <eagleos/smp.h>
#include <eagleos/vfs.h>
#include <eagleos/pmm.h>
#include <eagleos/string.h>

#include <stddef.h>
#include <stdint.h>

#define VMM_ADDR_MASK      0x000FFFFFFFFFF000ULL
#define VMM_FLAG_HUGE_PAGE (1ULL << 7)
#define IA32_EFER_MSR      0xC0000080U
#define IA32_EFER_NXE      (1ULL << 11)
#define CR4_LA57           (1ULL << 12)
#define PML4_SLOT_SIZE     (1ULL << 39)

static uint64_t vmm_hhdm_offset;
static struct vmm_address_space kernel_space;
static spinlock_t region_lock = SPINLOCK_INIT;
static uint64_t next_map_virt;
static uint64_t map_limit_virt;
static uint64_t heap_region_base;
static uint64_t heap_region_limit;
static uint64_t nx_mask;
static bool vmm_ready;

static inline uint64_t read_cr3(void)
{
    uint64_t value;
    __asm__ volatile ("movq %%cr3, %0" : "=r"(value));
    return value;
}

static inline void write_cr3(uint64_t value)
{
    __asm__ volatile ("movq %0, %%cr3" : : "r"(value) : "memory");
}

static inline uint64_t read_cr4(void)
{
    uint64_t value;
    __asm__ volatile ("movq %%cr4, %0" : "=r"(value));
    return value;
}

static inline uint64_t read_msr(uint32_t msr)
{
    uint32_t low;
    uint32_t high;
    __asm__ volatile ("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return ((uint64_t)high << 32) | low;
}

static inline void invlpg(uint64_t virt)
{
    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
}

static uint64_t *phys_to_table(uint64_t phys)
{
    return (uint64_t *)(uintptr_t)(vmm_hhdm_offset + (phys & VMM_ADDR_MASK));
}

static bool is_table_empty(const uint64_t *table)
{
    for (size_t i = 0; i < 512U; i++) {
        if ((table[i] & VMM_FLAG_PRESENT) != 0) {
            return false;
        }
    }
    return true;
}

static uint64_t *get_or_create_table(uint64_t *parent, size_t index, bool allow_user)
{
    uint64_t entry = parent[index];

    if ((entry & VMM_FLAG_PRESENT) != 0) {
        if ((entry & VMM_FLAG_HUGE_PAGE) != 0) {
            return NULL;
        }
        if (allow_user && (entry & VMM_FLAG_USER) == 0) {
            parent[index] = entry | VMM_FLAG_USER;
        }
        return phys_to_table(entry);
    }

    void *page = pmm_alloc_page();
    if (page == NULL) {
        return NULL;
    }

    uint64_t phys = pmm_virt_to_phys(page);
    if (phys == 0) {
        (void)pmm_free_page(page);
        return NULL;
    }

    uint64_t table_flags = VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE;
    if (allow_user) {
        table_flags |= VMM_FLAG_USER;
    }

    parent[index] = (phys & VMM_ADDR_MASK) | table_flags;
    return (uint64_t *)page;
}

static bool reserve_higher_half_slot(uint64_t *pml4, uint64_t *base_out, uint64_t *limit_out)
{
    for (size_t slot = 509U; slot >= 257U; slot--) {
        if ((pml4[slot] & VMM_FLAG_PRESENT) != 0) {
            continue;
        }

        /*
         * Pre-allocate the top-level PDPT for this kernel slot so that
         * every address space cloned via vmm_create_address_space() shares
         * future MMIO and kernel heap mappings automatically.
         */
        void *pdpt = pmm_alloc_page();
        if (pdpt == NULL) {
            return false;
        }

        uint64_t pdpt_phys = pmm_virt_to_phys(pdpt);
        if (pdpt_phys == 0) {
            (void)pmm_free_page(pdpt);
            return false;
        }

        pml4[slot] = (pdpt_phys & VMM_ADDR_MASK) | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE;
        *base_out = 0xFFFF000000000000ULL | ((uint64_t)slot << 39);
        *limit_out = *base_out + PML4_SLOT_SIZE;
        return true;
    }

    return false;
}

#define IA32_PAT_MSR 0x277U

static inline void write_msr(uint32_t msr, uint64_t val)
{
    uint32_t lo = (uint32_t)(val & 0xFFFFFFFFULL);
    uint32_t hi = (uint32_t)(val >> 32);
    __asm__ volatile ("wrmsr" : : "c"(msr), "a"(lo), "d"(hi) : "memory");
}

static void vmm_enable_pat_wc(void)
{
    uint32_t eax = 1U, ebx = 0U, ecx = 0U, edx = 0U;
    __asm__ volatile ("cpuid" : "+a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx));
    if ((edx & (1U << 16)) == 0U) { return; } /* CPUID.01H:EDX.PAT[16] */

    /* Remap PAT1 (PWT=1, PCD=0, PAT=0) from WT(0x04) to WC(0x01).
     * PAT0 (WB) and PAT3 (UC, used by vmm_map_mmio PWT=1|PCD=1) remain untouched. */
    uint64_t pat = read_msr(IA32_PAT_MSR);
    pat = (pat & ~0x000000000000FF00ULL) | 0x0000000000000100ULL;
    write_msr(IA32_PAT_MSR, pat);
}

void vmm_init_ap_pat(void)
{
    vmm_enable_pat_wc();
}

bool vmm_init(uint64_t hhdm_offset)
{
    vmm_ready = false;
    vmm_hhdm_offset = hhdm_offset;
    kernel_space.pml4_phys = 0;
    spinlock_init(&kernel_space.lock);
    spinlock_init(&region_lock);
    next_map_virt = 0;
    map_limit_virt = 0;
    heap_region_base = 0;
    heap_region_limit = 0;
    nx_mask = 0;

    if (hhdm_offset == 0 || !pmm_is_initialized()) {
        return false;
    }

    /* Require 4-level paging (default in Limine without LA57 request). */
    if ((read_cr4() & CR4_LA57) != 0) {
        return false;
    }

    uint64_t pml4_phys = read_cr3() & VMM_ADDR_MASK;
    if (pml4_phys == 0) {
        return false;
    }

    vmm_enable_pat_wc();
    uint64_t efer = read_msr(IA32_EFER_MSR);
    if ((efer & IA32_EFER_NXE) != 0) {
        nx_mask = VMM_FLAG_NO_EXECUTE;
    }

    uint64_t *pml4 = phys_to_table(pml4_phys);

    if (!reserve_higher_half_slot(pml4, &next_map_virt, &map_limit_virt)) {
        return false;
    }

    if (!reserve_higher_half_slot(pml4, &heap_region_base, &heap_region_limit)) {
        return false;
    }

    kernel_space.pml4_phys = pml4_phys;
    vmm_ready = true;
    return true;
}

bool vmm_is_initialized(void)
{
    return vmm_ready;
}

struct vmm_address_space *vmm_kernel_space(void)
{
    return vmm_ready ? &kernel_space : NULL;
}


static volatile uint64_t vmm_demand_faults = 0ULL;

uint64_t vmm_demand_fault_count(void)
{
    return __atomic_load_n(&vmm_demand_faults, __ATOMIC_RELAXED);
}

void vmm_mm_lock(struct vmm_address_space *space)
{
    if (space == NULL) { return; }
    while (__atomic_exchange_n(&space->mm_busy, 1U, __ATOMIC_ACQUIRE) != 0U) {
        if (sched_is_initialized()) { sched_yield(); }
        else { __asm__ volatile ("pause" ::: "memory"); }
    }
}

void vmm_mm_unlock(struct vmm_address_space *space)
{
    if (space == NULL) { return; }
    __atomic_store_n(&space->mm_busy, 0U, __ATOMIC_RELEASE);
}

static bool vma_ensure_table_locked(struct vmm_address_space *space)
{
    if (space == NULL) { return false; }
    if (space->vmas != NULL) { return true; }
    if (!heap_is_initialized()) { return false; }
    space->vmas = (struct vmm_vma *)kcalloc(VMM_MAX_VMAS, sizeof(struct vmm_vma));
    return space->vmas != NULL;
}

static int vma_alloc_slot_locked(struct vmm_address_space *space)
{
    if (!vma_ensure_table_locked(space)) { return -1; }
    for (size_t i = 0U; i < VMM_MAX_VMAS; i++) {
        if (!space->vmas[i].used) { return (int)i; }
    }
    return -1;
}

static struct vmm_vma *vma_find_locked(struct vmm_address_space *space, uint64_t va)
{
    if (space == NULL || space->vmas == NULL) { return NULL; }
    for (size_t i = 0U; i < VMM_MAX_VMAS; i++) {
        if (space->vmas[i].used && va >= space->vmas[i].start && va < space->vmas[i].end) {
            return &space->vmas[i];
        }
    }
    return NULL;
}

static void vma_release_slot_locked(struct vmm_vma *v)
{
    if (v == NULL || !v->used) { return; }
    if (v->file_node != NULL) {
        vfs_node_unref(v->file_node);
    }
    memset(v, 0, sizeof(*v));
}

void vmm_vma_remove_range_locked(struct vmm_address_space *space, uint64_t start, uint64_t end)
{
    if (space == NULL || space->vmas == NULL || start >= end) { return; }

    for (size_t i = 0U; i < VMM_MAX_VMAS; i++) {
        struct vmm_vma *v = &space->vmas[i];
        if (!v->used || v->end <= start || v->start >= end) { continue; }

        if (start <= v->start && end >= v->end) {
            /* Fully covered */
            vma_release_slot_locked(v);
        } else if (start <= v->start && end < v->end) {
            /* Trim left prefix */
            uint64_t delta = end - v->start;
            v->start = end;
            if ((v->flags & VMA_FLAG_FILE) != 0U) {
                v->file_offset += delta;
                v->file_len = (v->file_len > delta) ? (v->file_len - delta) : 0ULL;
            }
        } else if (start > v->start && end >= v->end) {
            /* Trim right suffix */
            v->end = start;
            uint64_t span = v->end - v->start;
            if ((v->flags & VMA_FLAG_FILE) != 0U && v->file_len > span) {
                v->file_len = span;
            }
        } else {
            /* Middle punch: split into [v->start, start) and [end, old_end) */
            int rslot = vma_alloc_slot_locked(space);
            uint64_t old_start = v->start;
            uint64_t old_end   = v->end;
            uint64_t old_off   = v->file_offset;
            uint64_t old_flen  = v->file_len;

            v->end = start;
            if ((v->flags & VMA_FLAG_FILE) != 0U && v->file_len > (start - old_start)) {
                v->file_len = start - old_start;
            }

            if (rslot >= 0) {
                struct vmm_vma *rv = &space->vmas[rslot];
                uint64_t rdelta = end - old_start;
                rv->used        = true;
                rv->start       = end;
                rv->end         = old_end;
                rv->prot        = v->prot;
                rv->flags       = v->flags;
                rv->file_node   = v->file_node;
                if (rv->file_node != NULL) { vfs_node_ref(rv->file_node); }
                rv->file_offset = ((v->flags & VMA_FLAG_FILE) != 0U) ? (old_off + rdelta) : 0ULL;
                rv->file_len    = ((v->flags & VMA_FLAG_FILE) != 0U && old_flen > rdelta)
                                      ? (old_flen - rdelta) : 0ULL;
            }
        }
    }
}

bool vmm_vma_add_locked(
    struct vmm_address_space *space,
    uint64_t start,
    uint64_t end,
    uint32_t prot,
    uint32_t flags,
    struct vfs_node *file_node,
    uint64_t file_offset,
    uint64_t file_len
)
{
    if (space == NULL || start >= end) { return false; }
    if (!vma_ensure_table_locked(space)) { return false; }

    vmm_vma_remove_range_locked(space, start, end);

    int slot = vma_alloc_slot_locked(space);
    if (slot < 0) { return false; }

    struct vmm_vma *v = &space->vmas[slot];
    memset(v, 0, sizeof(*v));
    v->used        = true;
    v->start       = start;
    v->end         = end;
    v->prot        = prot;
    v->flags       = flags;
    v->file_node   = file_node;
    v->file_offset = file_offset;
    v->file_len    = file_len;
    if (file_node != NULL) {
        vfs_node_ref(file_node);
    }
    return true;
}

bool vmm_vma_protect_range_locked(struct vmm_address_space *space, uint64_t start, uint64_t end, uint32_t new_prot)
{
    if (space == NULL || space->vmas == NULL || start >= end) { return true; }

    /* Collect overlapping VMAs first so splitting doesn't revisit newly created pieces. */
    size_t orig_indices[VMM_MAX_VMAS];
    size_t orig_cnt = 0U;
    for (size_t i = 0U; i < VMM_MAX_VMAS; i++) {
        if (space->vmas[i].used && space->vmas[i].end > start && space->vmas[i].start < end) {
            orig_indices[orig_cnt++] = i;
        }
    }

    for (size_t k = 0U; k < orig_cnt; k++) {
        struct vmm_vma *v = &space->vmas[orig_indices[k]];
        if (!v->used) { continue; }
        uint64_t ov_start = (start > v->start) ? start : v->start;
        uint64_t ov_end   = (end < v->end)     ? end   : v->end;
        if (ov_start >= ov_end) { continue; }

        if (ov_start == v->start && ov_end == v->end) {
            v->prot = new_prot;
            continue;
        }

        /* Save metadata of the overlapping slice, punch it out, then re-insert with new_prot. */
        uint32_t flags    = v->flags;
        struct vfs_node *fnode = v->file_node;
        if (fnode != NULL) { vfs_node_ref(fnode); }
        uint64_t delta    = ov_start - v->start;
        uint64_t foff     = ((flags & VMA_FLAG_FILE) != 0U) ? (v->file_offset + delta) : 0ULL;
        uint64_t flen     = 0ULL;
        if ((flags & VMA_FLAG_FILE) != 0U && v->file_len > delta) {
            flen = v->file_len - delta;
            if (flen > (ov_end - ov_start)) { flen = ov_end - ov_start; }
        }

        vmm_vma_remove_range_locked(space, ov_start, ov_end);
        bool ok = vmm_vma_add_locked(space, ov_start, ov_end, new_prot, flags, fnode, foff, flen);
        if (fnode != NULL) { vfs_node_unref(fnode); }
        if (!ok) { return false; }
    }
    return true;
}

static void vma_destroy_all(struct vmm_address_space *space)
{
    if (space == NULL || space->vmas == NULL) { return; }
    for (size_t i = 0U; i < VMM_MAX_VMAS; i++) {
        vma_release_slot_locked(&space->vmas[i]);
    }
    kfree(space->vmas);
    space->vmas = NULL;
}

static bool vma_clone_all_locked(struct vmm_address_space *dst, struct vmm_address_space *src)
{
    if (src == NULL || src->vmas == NULL) { return true; }
    if (!vma_ensure_table_locked(dst)) { return false; }
    for (size_t i = 0U; i < VMM_MAX_VMAS; i++) {
        const struct vmm_vma *sv = &src->vmas[i];
        if (!sv->used) { continue; }
        dst->vmas[i] = *sv;
        if (dst->vmas[i].file_node != NULL) {
            vfs_node_ref(dst->vmas[i].file_node);
        }
    }
    return true;
}

size_t vmm_vma_snapshot(struct vmm_address_space *space, struct vmm_vma_info *out, size_t max_entries)
{
    if (space == NULL || out == NULL || max_entries == 0U) { return 0U; }
    vmm_mm_lock(space);
    size_t count = 0U;
    if (space->vmas != NULL) {
        for (size_t i = 0U; i < VMM_MAX_VMAS && count < max_entries; i++) {
            const struct vmm_vma *v = &space->vmas[i];
            if (!v->used) { continue; }
            out[count].start       = v->start;
            out[count].end         = v->end;
            out[count].file_offset = v->file_offset;
            out[count].prot        = v->prot;
            out[count].flags       = v->flags;
            count++;
        }
    }
    vmm_mm_unlock(space);

    /* Simple insertion sort by start VA so /proc/<pid>/maps is clean & monotonic */
    for (size_t i = 1U; i < count; i++) {
        struct vmm_vma_info key = out[i];
        size_t j = i;
        while (j > 0U && out[j - 1U].start > key.start) {
            out[j] = out[j - 1U];
            j--;
        }
        out[j] = key;
    }
    return count;
}

bool vmm_handle_page_fault(
    struct vmm_address_space *space,
    uint64_t fault_va,
    bool is_present,
    bool is_write,
    bool is_exec
)
{
    if (!vmm_ready || space == NULL || space->pml4_phys == 0 ||
        fault_va < VMM_PAGE_SIZE || fault_va >= 0x0000800000000000ULL) {
        return false;
    }

    if (is_present) {
        if (is_write && !is_exec) {
            return vmm_handle_cow_fault(space, fault_va);
        }
        return false;
    }

    uint64_t va = fault_va & ~(VMM_PAGE_SIZE - 1ULL);

    /* Step 1: Inspect VMA under mm_lock, copy backing metadata, then release before I/O */
    vmm_mm_lock(space);
    struct vmm_vma *v = vma_find_locked(space, va);
    if (v == NULL) {
        vmm_mm_unlock(space);
        return false;
    }

    /* Enforce VMA permissions (reject PROT_NONE, write to RO, exec on NX) */
    if (v->prot == 0U) { vmm_mm_unlock(space); return false; }
    if (is_write && (v->prot & VMA_PROT_WRITE) == 0U) { vmm_mm_unlock(space); return false; }
    if (is_exec  && (v->prot & VMA_PROT_EXEC)  == 0U) { vmm_mm_unlock(space); return false; }
    if (!is_write && !is_exec && (v->prot & VMA_PROT_READ) == 0U) { vmm_mm_unlock(space); return false; }

    /* Only anonymous private or file-backed private VMAs are demand-faulted */
    bool is_file = ((v->flags & VMA_FLAG_FILE) != 0U) && (v->file_node != NULL);
    bool is_anon = ((v->flags & VMA_FLAG_ANON) != 0U);
    if (!is_anon && !is_file) {
        vmm_mm_unlock(space);
        return false;
    }

    uint32_t prot  = v->prot;
    uint32_t flags = v->flags;
    struct vfs_node *fnode = is_file ? v->file_node : NULL;
    uint64_t page_off = va - v->start;
    uint64_t foff  = is_file ? (v->file_offset + page_off) : 0ULL;
    uint64_t flen  = (is_file && v->file_len > page_off) ? (v->file_len - page_off) : 0ULL;
    if (fnode != NULL) { vfs_node_ref(fnode); }
    vmm_mm_unlock(space);

    /* Step 2: Allocate zeroed 4 KiB physical page and populate file data outside all locks */
    void *page = pmm_alloc_page();
    if (page == NULL) {
        if (fnode != NULL) { vfs_node_unref(fnode); }
        return false;
    }

    if (fnode != NULL && flen > 0ULL && fnode->ops != NULL && fnode->ops->read != NULL) {
        size_t want = (flen < VMM_PAGE_SIZE) ? (size_t)flen : (size_t)VMM_PAGE_SIZE;
        (void)fnode->ops->read(fnode, foff, page, want);
    }
    if (fnode != NULL) { vfs_node_unref(fnode); }

    /* Step 3: Re-lock mm_busy, re-validate VMA & check sibling-thread race before mapping */
    vmm_mm_lock(space);
    struct vmm_vma *v2 = vma_find_locked(space, va);
    if (v2 == NULL || v2->prot == 0U ||
        (is_write && (v2->prot & VMA_PROT_WRITE) == 0U) ||
        (is_exec  && (v2->prot & VMA_PROT_EXEC)  == 0U)) {
        vmm_mm_unlock(space);
        (void)pmm_free_page(page);
        return false;
    }

    uint64_t existing_phys = 0ULL;
    if (vmm_translate(space, va, &existing_phys)) {
        /* A sibling thread already faulted this exact page in concurrently! */
        vmm_mm_unlock(space);
        (void)pmm_free_page(page);
        return true;
    }

    prot  = v2->prot;
    flags = v2->flags;
    uint64_t pte_flags = VMM_FLAG_USER;
    if ((prot & VMA_PROT_WRITE) != 0U) { pte_flags |= VMM_FLAG_WRITABLE; }
    if ((prot & VMA_PROT_EXEC)  == 0U) { pte_flags |= VMM_FLAG_NO_EXECUTE; }
    if ((flags & VMA_FLAG_SHARED) != 0U) { pte_flags |= VMM_FLAG_SHARED; }

    uint64_t phys = pmm_virt_to_phys(page);
    bool mapped = vmm_map_page_in(space, va, phys, pte_flags);
    vmm_mm_unlock(space);

    if (!mapped) {
        (void)pmm_free_page(page);
        return false;
    }

    __atomic_fetch_add(&vmm_demand_faults, 1ULL, __ATOMIC_RELAXED);
    return true;
}

bool vmm_create_address_space(struct vmm_address_space *out_space)
{
    if (!vmm_ready || out_space == NULL) {
        return false;
    }

    void *new_pml4_virt = pmm_alloc_page();
    if (new_pml4_virt == NULL) {
        return false;
    }

    uint64_t new_pml4_phys = pmm_virt_to_phys(new_pml4_virt);
    if (new_pml4_phys == 0) {
        (void)pmm_free_page(new_pml4_virt);
        return false;
    }

    uint64_t flags = spinlock_irq_save(&kernel_space.lock);
    const uint64_t *kpml4 = phys_to_table(kernel_space.pml4_phys);
    uint64_t *npml4 = (uint64_t *)new_pml4_virt;

    /* Lower half (0..255) stays zeroed for Ring 3; upper half shares kernel mappings. */
    for (size_t i = 256U; i < 512U; i++) {
        npml4[i] = kpml4[i];
    }
    spinlock_irq_restore(&kernel_space.lock, flags);

    out_space->pml4_phys = new_pml4_phys;
    out_space->refcount = 1U;
    out_space->brk_base = 0ULL;
    out_space->brk_end = 0ULL;
    out_space->mmap_next = 0ULL;
    spinlock_init(&out_space->lock);
    return true;
}

bool vmm_clone_address_space_cow(
    struct vmm_address_space *dst_space,
    struct vmm_address_space *src_space
)
{
    if (!vmm_ready || dst_space == NULL || src_space == NULL ||
        src_space->pml4_phys == 0 || src_space == &kernel_space) {
        return false;
    }

    if (!vmm_create_address_space(dst_space)) {
        return false;
    }

    bool src_active = ((read_cr3() & VMM_ADDR_MASK) == src_space->pml4_phys);
    bool cow_marked = false;
    uint64_t irq = spinlock_irq_save(&src_space->lock);

    uint64_t *src_pml4 = phys_to_table(src_space->pml4_phys);
    uint64_t *dst_pml4 = phys_to_table(dst_space->pml4_phys);

    for (size_t pml4_i = 0; pml4_i < 256U; pml4_i++) {
        uint64_t pml4e = src_pml4[pml4_i];
        if ((pml4e & VMM_FLAG_PRESENT) == 0) { continue; }

        uint64_t *src_pdpt = phys_to_table(pml4e);
        for (size_t pdpt_i = 0; pdpt_i < 512U; pdpt_i++) {
            uint64_t pdpte = src_pdpt[pdpt_i];
            if ((pdpte & VMM_FLAG_PRESENT) == 0 || (pdpte & VMM_FLAG_HUGE_PAGE) != 0) {
                continue;
            }

            uint64_t *src_pd = phys_to_table(pdpte);
            for (size_t pd_i = 0; pd_i < 512U; pd_i++) {
                uint64_t pde = src_pd[pd_i];
                if ((pde & VMM_FLAG_PRESENT) == 0 || (pde & VMM_FLAG_HUGE_PAGE) != 0) {
                    continue;
                }

                uint64_t *src_pt = phys_to_table(pde);
                for (size_t pt_i = 0; pt_i < 512U; pt_i++) {
                    uint64_t pte = src_pt[pt_i];
                    if ((pte & VMM_FLAG_PRESENT) == 0) { continue; }

                    uint64_t phys = pte & VMM_ADDR_MASK;
                    uint64_t va = ((uint64_t)pml4_i << 39) |
                                  ((uint64_t)pdpt_i << 30) |
                                  ((uint64_t)pd_i << 21) |
                                  ((uint64_t)pt_i << 12);

                    bool is_device = (pte & VMM_FLAG_DEVICE) != 0;

                    /* Mark private writable pages read-only + CoW; keep MAP_SHARED/DEVICE writable. */
                    if (!is_device && (pte & VMM_FLAG_WRITABLE) != 0 && (pte & VMM_FLAG_SHARED) == 0) {
                        pte = (pte & ~VMM_FLAG_WRITABLE) | VMM_FLAG_COW;
                        src_pt[pt_i] = pte;
                        cow_marked = true;
                        if (src_active) {
                            invlpg(va);
                        }
                    }

                    if (!is_device && !pmm_ref_phys(phys)) {
                        spinlock_irq_restore(&src_space->lock, irq);
                        (void)vmm_destroy_address_space(dst_space, true);
                        return false;
                    }

                    uint64_t *dst_pdpt = get_or_create_table(dst_pml4, pml4_i, true);
                    uint64_t *dst_pd = (dst_pdpt != NULL) ? get_or_create_table(dst_pdpt, pdpt_i, true) : NULL;
                    uint64_t *dst_pt = (dst_pd != NULL) ? get_or_create_table(dst_pd, pd_i, true) : NULL;
                    if (dst_pt == NULL) {
                        if (!is_device) {
                            void *pv = pmm_phys_to_virt(phys);
                            if (pv != NULL) { (void)pmm_free_page(pv); }
                        }
                        spinlock_irq_restore(&src_space->lock, irq);
                        (void)vmm_destroy_address_space(dst_space, true);
                        return false;
                    }

                    dst_pt[pt_i] = pte;
                }
            }
        }
    }

    dst_space->brk_base = src_space->brk_base;
    dst_space->brk_end = src_space->brk_end;
    dst_space->mmap_next = src_space->mmap_next;
    spinlock_irq_restore(&src_space->lock, irq);
    if (!vma_clone_all_locked(dst_space, src_space)) {
        (void)vmm_destroy_address_space(dst_space, true);
        return false;
    }
    if (cow_marked) {
        smp_tlb_shootdown(0ULL, 0U);
    }
    return true;
}

bool vmm_handle_cow_fault(struct vmm_address_space *space, uint64_t fault_va)
{
    if (!vmm_ready || space == NULL || space->pml4_phys == 0 ||
        fault_va >= 0x0000800000000000ULL) {
        return false;
    }

    uint64_t va = fault_va & ~(VMM_PAGE_SIZE - 1ULL);
    size_t pml4_i = (size_t)((va >> 39) & 0x1FFU);
    size_t pdpt_i = (size_t)((va >> 30) & 0x1FFU);
    size_t pd_i   = (size_t)((va >> 21) & 0x1FFU);
    size_t pt_i   = (size_t)((va >> 12) & 0x1FFU);

    uint64_t irq = spinlock_irq_save(&space->lock);
    const uint64_t *pml4 = phys_to_table(space->pml4_phys);
    if ((pml4[pml4_i] & VMM_FLAG_PRESENT) == 0) {
        spinlock_irq_restore(&space->lock, irq);
        return false;
    }
    const uint64_t *pdpt = phys_to_table(pml4[pml4_i]);
    if ((pdpt[pdpt_i] & VMM_FLAG_PRESENT) == 0 || (pdpt[pdpt_i] & VMM_FLAG_HUGE_PAGE) != 0) {
        spinlock_irq_restore(&space->lock, irq);
        return false;
    }
    const uint64_t *pd = phys_to_table(pdpt[pdpt_i]);
    if ((pd[pd_i] & VMM_FLAG_PRESENT) == 0 || (pd[pd_i] & VMM_FLAG_HUGE_PAGE) != 0) {
        spinlock_irq_restore(&space->lock, irq);
        return false;
    }
    uint64_t *pt = phys_to_table(pd[pd_i]);
    uint64_t pte = pt[pt_i];

    if ((pte & (VMM_FLAG_PRESENT | VMM_FLAG_USER | VMM_FLAG_COW)) !=
        (VMM_FLAG_PRESENT | VMM_FLAG_USER | VMM_FLAG_COW)) {
        spinlock_irq_restore(&space->lock, irq);
        return false;
    }

    uint64_t old_phys = pte & VMM_ADDR_MASK;
    uint16_t refs = pmm_get_refcount(old_phys);

    if (refs <= 1U) {
        /* Sole remaining owner: promote back to writable in-place without copying. */
        pt[pt_i] = (pte & ~VMM_FLAG_COW) | VMM_FLAG_WRITABLE;
        if ((read_cr3() & VMM_ADDR_MASK) == space->pml4_phys) {
            invlpg(va);
        }
        spinlock_irq_restore(&space->lock, irq);
        smp_tlb_shootdown(va, 1U);
        return true;
    }

    void *fresh_virt = pmm_alloc_page();
    if (fresh_virt == NULL) {
        spinlock_irq_restore(&space->lock, irq);
        return false;
    }

    void *old_virt = pmm_phys_to_virt(old_phys);
    if (old_virt == NULL) {
        (void)pmm_free_page(fresh_virt);
        spinlock_irq_restore(&space->lock, irq);
        return false;
    }

    memcpy(fresh_virt, old_virt, VMM_PAGE_SIZE);
    uint64_t fresh_phys = pmm_virt_to_phys(fresh_virt);
    uint64_t new_flags = (pte & ~VMM_ADDR_MASK & ~VMM_FLAG_COW) | VMM_FLAG_WRITABLE;
    pt[pt_i] = (fresh_phys & VMM_ADDR_MASK) | new_flags;

    if ((read_cr3() & VMM_ADDR_MASK) == space->pml4_phys) {
        invlpg(va);
    }

    spinlock_irq_restore(&space->lock, irq);
    smp_tlb_shootdown(va, 1U);

    /* Release our reference to the old shared page. */
    (void)pmm_free_page(old_virt);
    return true;
}

bool vmm_destroy_address_space(struct vmm_address_space *space, bool free_user_pages)
{
    if (!vmm_ready || space == NULL || space == &kernel_space ||
        space->pml4_phys == 0 || space->pml4_phys == kernel_space.pml4_phys) {
        return false;
    }

    if ((read_cr3() & VMM_ADDR_MASK) == space->pml4_phys) {
        return false;
    }

    uint64_t flags = spinlock_irq_save(&space->lock);
    uint64_t *pml4 = phys_to_table(space->pml4_phys);

    for (size_t pml4_i = 0; pml4_i < 256U; pml4_i++) {
        uint64_t pml4e = pml4[pml4_i];
        if ((pml4e & VMM_FLAG_PRESENT) == 0) {
            continue;
        }

        uint64_t *pdpt = phys_to_table(pml4e);
        for (size_t pdpt_i = 0; pdpt_i < 512U; pdpt_i++) {
            uint64_t pdpte = pdpt[pdpt_i];
            if ((pdpte & VMM_FLAG_PRESENT) == 0 ||
                (pdpte & VMM_FLAG_HUGE_PAGE) != 0) {
                continue;
            }

            uint64_t *pd = phys_to_table(pdpte);
            for (size_t pd_i = 0; pd_i < 512U; pd_i++) {
                uint64_t pde = pd[pd_i];
                if ((pde & VMM_FLAG_PRESENT) == 0 ||
                    (pde & VMM_FLAG_HUGE_PAGE) != 0) {
                    continue;
                }

                uint64_t *pt = phys_to_table(pde);
                if (free_user_pages) {
                    for (size_t pt_i = 0; pt_i < 512U; pt_i++) {
                        uint64_t pte = pt[pt_i];
                        if ((pte & VMM_FLAG_PRESENT) != 0 && (pte & VMM_FLAG_DEVICE) == 0) {
                            void *leaf = pmm_phys_to_virt(pte & VMM_ADDR_MASK);
                            if (leaf != NULL) {
                                (void)pmm_free_page(leaf);
                            }
                        }
                    }
                }
                (void)pmm_free_page(pt);
            }
            (void)pmm_free_page(pd);
        }
        (void)pmm_free_page(pdpt);
        pml4[pml4_i] = 0;
    }

    uint64_t old_pml4_phys = space->pml4_phys;
    space->pml4_phys = 0;
    spinlock_irq_restore(&space->lock, flags);

    vma_destroy_all(space);

    void *pml4_virt = pmm_phys_to_virt(old_pml4_phys);
    if (pml4_virt != NULL) {
        (void)pmm_free_page(pml4_virt);
    }

    return true;
}

void vmm_switch_address_space(const struct vmm_address_space *space)
{
    if (!vmm_ready || space == NULL || space->pml4_phys == 0) {
        return;
    }

    if ((read_cr3() & VMM_ADDR_MASK) != space->pml4_phys) {
        write_cr3(space->pml4_phys);
    }
}

bool vmm_map_page_in(
    struct vmm_address_space *space,
    uint64_t virt,
    uint64_t phys,
    uint64_t flags
)
{
    if (!vmm_ready || space == NULL || space->pml4_phys == 0) {
        return false;
    }

    if ((virt & (VMM_PAGE_SIZE - 1)) != 0 ||
        (phys & (VMM_PAGE_SIZE - 1)) != 0) {
        return false;
    }

    size_t pml4_i = (size_t)((virt >> 39) & 0x1FFU);
    size_t pdpt_i = (size_t)((virt >> 30) & 0x1FFU);
    size_t pd_i   = (size_t)((virt >> 21) & 0x1FFU);
    size_t pt_i   = (size_t)((virt >> 12) & 0x1FFU);

    bool allow_user = ((flags & VMM_FLAG_USER) != 0) && (pml4_i < 256U);

    uint64_t irq_flags = spinlock_irq_save(&space->lock);
    uint64_t *pml4 = phys_to_table(space->pml4_phys);

    uint64_t *pdpt = get_or_create_table(pml4, pml4_i, allow_user);
    if (pdpt == NULL) {
        spinlock_irq_restore(&space->lock, irq_flags);
        return false;
    }

    uint64_t *pd = get_or_create_table(pdpt, pdpt_i, allow_user);
    if (pd == NULL) {
        spinlock_irq_restore(&space->lock, irq_flags);
        return false;
    }

    uint64_t *pt = get_or_create_table(pd, pd_i, allow_user);
    if (pt == NULL) {
        spinlock_irq_restore(&space->lock, irq_flags);
        return false;
    }

    uint64_t sanitized_flags = flags & ~(VMM_FLAG_NO_EXECUTE | VMM_FLAG_USER);
    if (allow_user) {
        sanitized_flags |= VMM_FLAG_USER;
    }
    if ((flags & VMM_FLAG_NO_EXECUTE) != 0) {
        sanitized_flags |= nx_mask;
    }

    pt[pt_i] = (phys & VMM_ADDR_MASK) | sanitized_flags | VMM_FLAG_PRESENT;

    if ((read_cr3() & VMM_ADDR_MASK) == space->pml4_phys || pml4_i >= 256U) {
        invlpg(virt);
    }

    spinlock_irq_restore(&space->lock, irq_flags);
    return true;
}

bool vmm_unmap_page_in(
    struct vmm_address_space *space,
    uint64_t virt,
    uint64_t *phys_out
)
{
    if (!vmm_ready || space == NULL || space->pml4_phys == 0) {
        return false;
    }

    if ((virt & (VMM_PAGE_SIZE - 1)) != 0) {
        return false;
    }

    size_t pml4_i = (size_t)((virt >> 39) & 0x1FFU);
    size_t pdpt_i = (size_t)((virt >> 30) & 0x1FFU);
    size_t pd_i   = (size_t)((virt >> 21) & 0x1FFU);
    size_t pt_i   = (size_t)((virt >> 12) & 0x1FFU);

    uint64_t irq_flags = spinlock_irq_save(&space->lock);
    uint64_t *pml4 = phys_to_table(space->pml4_phys);

    uint64_t pml4e = pml4[pml4_i];
    if ((pml4e & VMM_FLAG_PRESENT) == 0) {
        spinlock_irq_restore(&space->lock, irq_flags);
        return false;
    }

    uint64_t *pdpt = phys_to_table(pml4e);
    uint64_t pdpte = pdpt[pdpt_i];
    if ((pdpte & VMM_FLAG_PRESENT) == 0 || (pdpte & VMM_FLAG_HUGE_PAGE) != 0) {
        spinlock_irq_restore(&space->lock, irq_flags);
        return false;
    }

    uint64_t *pd = phys_to_table(pdpte);
    uint64_t pde = pd[pd_i];
    if ((pde & VMM_FLAG_PRESENT) == 0 || (pde & VMM_FLAG_HUGE_PAGE) != 0) {
        spinlock_irq_restore(&space->lock, irq_flags);
        return false;
    }

    uint64_t *pt = phys_to_table(pde);
    uint64_t pte = pt[pt_i];
    if ((pte & VMM_FLAG_PRESENT) == 0) {
        spinlock_irq_restore(&space->lock, irq_flags);
        return false;
    }

    if (phys_out != NULL) {
        *phys_out = ((pte & VMM_FLAG_DEVICE) != 0) ? 0ULL : (pte & VMM_ADDR_MASK);
    }

    pt[pt_i] = 0;

    if ((read_cr3() & VMM_ADDR_MASK) == space->pml4_phys || pml4_i >= 256U) {
        invlpg(virt);
    }

    /* Prune empty leaf/intermediate tables (keep shared higher-half PDPTs intact). */
    if (is_table_empty(pt)) {
        pd[pd_i] = 0;
        (void)pmm_free_page(pt);

        if (is_table_empty(pd)) {
            pdpt[pdpt_i] = 0;
            (void)pmm_free_page(pd);

            if (pml4_i < 256U && is_table_empty(pdpt)) {
                pml4[pml4_i] = 0;
                (void)pmm_free_page(pdpt);
            }
        }
    }

    spinlock_irq_restore(&space->lock, irq_flags);
    smp_tlb_shootdown(virt, 1U);
    return true;
}

bool vmm_translate(
    struct vmm_address_space *space,
    uint64_t virt,
    uint64_t *phys_out
)
{
    if (!vmm_ready || space == NULL || space->pml4_phys == 0) {
        return false;
    }

    size_t pml4_i = (size_t)((virt >> 39) & 0x1FFU);
    size_t pdpt_i = (size_t)((virt >> 30) & 0x1FFU);
    size_t pd_i   = (size_t)((virt >> 21) & 0x1FFU);
    size_t pt_i   = (size_t)((virt >> 12) & 0x1FFU);

    uint64_t irq_flags = spinlock_irq_save(&space->lock);
    const uint64_t *pml4 = phys_to_table(space->pml4_phys);

    uint64_t pml4e = pml4[pml4_i];
    if ((pml4e & VMM_FLAG_PRESENT) == 0) {
        spinlock_irq_restore(&space->lock, irq_flags);
        return false;
    }

    const uint64_t *pdpt = phys_to_table(pml4e);
    uint64_t pdpte = pdpt[pdpt_i];
    if ((pdpte & VMM_FLAG_PRESENT) == 0) {
        spinlock_irq_restore(&space->lock, irq_flags);
        return false;
    }

    if ((pdpte & VMM_FLAG_HUGE_PAGE) != 0) {
        if (phys_out != NULL) {
            *phys_out = (pdpte & 0x000FFFFFC0000000ULL) | (virt & 0x3FFFFFFFULL);
        }
        spinlock_irq_restore(&space->lock, irq_flags);
        return true;
    }

    const uint64_t *pd = phys_to_table(pdpte);
    uint64_t pde = pd[pd_i];
    if ((pde & VMM_FLAG_PRESENT) == 0) {
        spinlock_irq_restore(&space->lock, irq_flags);
        return false;
    }

    if ((pde & VMM_FLAG_HUGE_PAGE) != 0) {
        if (phys_out != NULL) {
            *phys_out = (pde & 0x000FFFFFFFE00000ULL) | (virt & 0x1FFFFFULL);
        }
        spinlock_irq_restore(&space->lock, irq_flags);
        return true;
    }

    const uint64_t *pt = phys_to_table(pde);
    uint64_t pte = pt[pt_i];
    if ((pte & VMM_FLAG_PRESENT) == 0) {
        spinlock_irq_restore(&space->lock, irq_flags);
        return false;
    }

    if (phys_out != NULL) {
        *phys_out = (pte & VMM_ADDR_MASK) | (virt & (VMM_PAGE_SIZE - 1));
    }

    spinlock_irq_restore(&space->lock, irq_flags);
    return true;
}

bool vmm_map_page(uint64_t virt, uint64_t phys, uint64_t flags)
{
    return vmm_map_page_in(&kernel_space, virt, phys, flags);
}

bool vmm_unmap_page(uint64_t virt, uint64_t *phys_out)
{
    return vmm_unmap_page_in(&kernel_space, virt, phys_out);
}

void *vmm_map_physical(uint64_t phys, size_t size, uint64_t flags)
{
    if (!vmm_ready || size == 0) {
        return NULL;
    }

    uint64_t offset = phys & (VMM_PAGE_SIZE - 1);
    uint64_t phys_base = phys & ~(VMM_PAGE_SIZE - 1);

    if (size > SIZE_MAX - (size_t)offset) {
        return NULL;
    }

    size_t span = size + (size_t)offset;
    size_t pages = (span + (size_t)(VMM_PAGE_SIZE - 1)) / (size_t)VMM_PAGE_SIZE;
    uint64_t bytes = (uint64_t)pages * VMM_PAGE_SIZE;

    uint64_t irq_flags = spinlock_irq_save(&region_lock);
    if (bytes > map_limit_virt - next_map_virt) {
        spinlock_irq_restore(&region_lock, irq_flags);
        return NULL;
    }

    uint64_t virt_base = next_map_virt;
    next_map_virt += bytes;
    spinlock_irq_restore(&region_lock, irq_flags);

    for (size_t i = 0; i < pages; i++) {
        uint64_t v = virt_base + (uint64_t)i * VMM_PAGE_SIZE;
        uint64_t p = phys_base + (uint64_t)i * VMM_PAGE_SIZE;
        if (!vmm_map_page(v, p, flags)) {
            for (size_t j = 0; j < i; j++) {
                (void)vmm_unmap_page(virt_base + (uint64_t)j * VMM_PAGE_SIZE, NULL);
            }
            return NULL;
        }
    }

    return (void *)(uintptr_t)(virt_base + offset);
}

void *vmm_map_mmio(uint64_t phys, size_t size)
{
    return vmm_map_physical(
        phys,
        size,
        VMM_FLAG_WRITABLE |
        VMM_FLAG_WRITE_THROUGH |
        VMM_FLAG_CACHE_DISABLE |
        VMM_FLAG_NO_EXECUTE
    );
}

void *vmm_map_ro(uint64_t phys, size_t size)
{
    return vmm_map_physical(phys, size, VMM_FLAG_NO_EXECUTE);
}

bool vmm_protect_range(
    struct vmm_address_space *space,
    uint64_t virt,
    size_t len,
    bool readable,
    bool writable,
    bool executable
)
{
    if (!vmm_ready || space == NULL || space->pml4_phys == 0 ||
        len == 0 || (virt & (VMM_PAGE_SIZE - 1ULL)) != 0 ||
        virt >= 0x0000800000000000ULL) {
        return false;
    }

    uint64_t aligned_len = ((uint64_t)len + VMM_PAGE_SIZE - 1ULL) & ~(VMM_PAGE_SIZE - 1ULL);
    if (aligned_len == 0 || aligned_len > 0x0000800000000000ULL - virt) {
        return false;
    }

    uint32_t new_prot = (readable ? VMA_PROT_READ : 0U) |
                        (writable ? VMA_PROT_WRITE : 0U) |
                        (executable ? VMA_PROT_EXEC : 0U);
    if (!vmm_vma_protect_range_locked(space, virt, virt + aligned_len, new_prot)) {
        return false;
    }

    bool active = ((read_cr3() & VMM_ADDR_MASK) == space->pml4_phys);
    bool touched_any_pte = false;

    for (uint64_t addr = virt; addr < virt + aligned_len; addr += VMM_PAGE_SIZE) {
        bool in_vma = (vma_find_locked(space, addr) != NULL);

        if (writable) {
            (void)vmm_handle_cow_fault(space, addr);
        }

        uint64_t irq = spinlock_irq_save(&space->lock);
        const uint64_t *pml4 = phys_to_table(space->pml4_phys);
        size_t pml4_i = (size_t)((addr >> 39) & 0x1FFU);
        size_t pdpt_i = (size_t)((addr >> 30) & 0x1FFU);
        size_t pd_i   = (size_t)((addr >> 21) & 0x1FFU);
        size_t pt_i   = (size_t)((addr >> 12) & 0x1FFU);

        uint64_t *pt = NULL;
        if ((pml4[pml4_i] & VMM_FLAG_PRESENT) != 0) {
            const uint64_t *pdpt = phys_to_table(pml4[pml4_i]);
            if ((pdpt[pdpt_i] & VMM_FLAG_PRESENT) != 0 && (pdpt[pdpt_i] & VMM_FLAG_HUGE_PAGE) == 0) {
                const uint64_t *pd = phys_to_table(pdpt[pdpt_i]);
                if ((pd[pd_i] & VMM_FLAG_PRESENT) != 0 && (pd[pd_i] & VMM_FLAG_HUGE_PAGE) == 0) {
                    pt = phys_to_table(pd[pd_i]);
                }
            }
        }

        if (pt == NULL || (pt[pt_i] & VMM_FLAG_PRESENT) == 0) {
            spinlock_irq_restore(&space->lock, irq);
            if (in_vma) {
                /* Demand-paged VMA page not faulted yet: VMA prot already updated! */
                continue;
            }
            return false;
        }

        uint64_t pte = pt[pt_i];
        if (!in_vma && (pte & VMM_FLAG_USER) == 0) {
            spinlock_irq_restore(&space->lock, irq);
            return false;
        }

        if (new_prot == 0U) {
            /* PROT_NONE: deny Ring 3 access while preserving page until re-protected or unmapped */
            pte &= ~(VMM_FLAG_USER | VMM_FLAG_WRITABLE);
            pte |= VMM_FLAG_NO_EXECUTE;
        } else {
            pte |= VMM_FLAG_USER;
            if (writable) {
                pte = (pte & ~VMM_FLAG_COW) | VMM_FLAG_WRITABLE;
            } else {
                pte &= ~VMM_FLAG_WRITABLE;
            }
            if (executable) {
                pte &= ~VMM_FLAG_NO_EXECUTE;
            } else {
                pte |= VMM_FLAG_NO_EXECUTE;
            }
        }

        pt[pt_i] = pte;
        touched_any_pte = true;
        if (active) {
            invlpg(addr);
        }
        spinlock_irq_restore(&space->lock, irq);
    }

    if (touched_any_pte) {
        smp_tlb_shootdown(virt, (size_t)(aligned_len / VMM_PAGE_SIZE));
    }
    return true;
}

bool vmm_check_user_range(
    struct vmm_address_space *space,
    uint64_t virt,
    size_t len,
    bool require_writable
)
{
    if (!vmm_ready || space == NULL || space->pml4_phys == 0) {
        return false;
    }
    if (len == 0) {
        return virt < 0x0000800000000000ULL;
    }
    if (virt == 0 || virt >= 0x0000800000000000ULL ||
        len > (size_t)(0x0000800000000000ULL - virt)) {
        return false;
    }

    uint64_t start_page = virt & ~(VMM_PAGE_SIZE - 1ULL);
    uint64_t end_addr = virt + (uint64_t)len;

    uint64_t irq_flags = spinlock_irq_save(&space->lock);
    const uint64_t *pml4 = phys_to_table(space->pml4_phys);

    for (uint64_t addr = start_page; addr < end_addr; addr += VMM_PAGE_SIZE) {
        for (int attempt = 0; attempt < 2; attempt++) {
            size_t pml4_i = (size_t)((addr >> 39) & 0x1FFU);
            size_t pdpt_i = (size_t)((addr >> 30) & 0x1FFU);
            size_t pd_i   = (size_t)((addr >> 21) & 0x1FFU);
            size_t pt_i   = (size_t)((addr >> 12) & 0x1FFU);

            bool present_user = false;
            uint64_t pte = 0ULL;

            uint64_t pml4e = pml4[pml4_i];
            if ((pml4e & (VMM_FLAG_PRESENT | VMM_FLAG_USER)) == (VMM_FLAG_PRESENT | VMM_FLAG_USER)) {
                const uint64_t *pdpt = phys_to_table(pml4e);
                uint64_t pdpte = pdpt[pdpt_i];
                if ((pdpte & (VMM_FLAG_PRESENT | VMM_FLAG_USER)) == (VMM_FLAG_PRESENT | VMM_FLAG_USER) &&
                    (pdpte & VMM_FLAG_HUGE_PAGE) == 0) {
                    const uint64_t *pd = phys_to_table(pdpte);
                    uint64_t pde = pd[pd_i];
                    if ((pde & (VMM_FLAG_PRESENT | VMM_FLAG_USER)) == (VMM_FLAG_PRESENT | VMM_FLAG_USER) &&
                        (pde & VMM_FLAG_HUGE_PAGE) == 0) {
                        const uint64_t *pt = phys_to_table(pde);
                        pte = pt[pt_i];
                        if ((pte & (VMM_FLAG_PRESENT | VMM_FLAG_USER)) == (VMM_FLAG_PRESENT | VMM_FLAG_USER)) {
                            present_user = true;
                        }
                    }
                }
            }

            if (!present_user) {
                /* If already present without VMM_FLAG_USER (e.g. PROT_NONE), reject immediately */
                bool is_prot_none = ((pte & VMM_FLAG_PRESENT) != 0ULL && (pte & VMM_FLAG_USER) == 0ULL);
                spinlock_irq_restore(&space->lock, irq_flags);
                if (is_prot_none || attempt > 0 ||
                    !vmm_handle_page_fault(space, addr, false, require_writable, false)) {
                    return false;
                }
                irq_flags = spinlock_irq_save(&space->lock);
                pml4 = phys_to_table(space->pml4_phys);
                continue;
            }

            if (require_writable && (pte & VMM_FLAG_WRITABLE) == 0) {
                if ((pte & VMM_FLAG_COW) == 0) {
                    spinlock_irq_restore(&space->lock, irq_flags);
                    return false;
                }
                spinlock_irq_restore(&space->lock, irq_flags);
                if (!vmm_handle_cow_fault(space, addr)) {
                    return false;
                }
                irq_flags = spinlock_irq_save(&space->lock);
                pml4 = phys_to_table(space->pml4_phys);
            }
            break;
        }
    }

    spinlock_irq_restore(&space->lock, irq_flags);
    return true;
}

uint64_t vmm_heap_base(void)
{
    return heap_region_base;
}

uint64_t vmm_heap_limit(void)
{
    return heap_region_limit;
}
