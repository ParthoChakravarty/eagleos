#include <eagleos/vmm.h>
#include <eagleos/pmm.h>

#include <stddef.h>
#include <stdint.h>

#define VMM_PAGE_SIZE      4096ULL
#define VMM_ADDR_MASK      0x000FFFFFFFFFF000ULL
#define VMM_FLAG_HUGE_PAGE (1ULL << 7)
#define IA32_EFER_MSR      0xC0000080U
#define IA32_EFER_NXE      (1ULL << 11)
#define CR4_LA57           (1ULL << 12)

static uint64_t vmm_hhdm_offset;
static uint64_t pml4_phys_addr;
static uint64_t next_map_virt;
static uint64_t map_limit_virt;
static uint64_t nx_mask;
static bool vmm_ready;

static inline uint64_t read_cr3(void)
{
    uint64_t value;
    __asm__ volatile ("movq %%cr3, %0" : "=r"(value));
    return value;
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

static uint64_t *get_or_create_table(uint64_t *parent, size_t index)
{
    uint64_t entry = parent[index];

    if (entry & VMM_FLAG_PRESENT) {
        if (entry & VMM_FLAG_HUGE_PAGE) {
            return NULL;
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

    parent[index] = (phys & VMM_ADDR_MASK) | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE;
    return (uint64_t *)page;
}

bool vmm_init(uint64_t hhdm_offset)
{
    vmm_ready = false;
    vmm_hhdm_offset = hhdm_offset;
    pml4_phys_addr = 0;
    next_map_virt = 0;
    map_limit_virt = 0;
    nx_mask = 0;

    if (hhdm_offset == 0 || !pmm_is_initialized()) {
        return false;
    }

    /* Require 4-level paging (default in Limine without LA57 request). */
    if ((read_cr4() & CR4_LA57) != 0) {
        return false;
    }

    pml4_phys_addr = read_cr3() & VMM_ADDR_MASK;
    if (pml4_phys_addr == 0) {
        return false;
    }

    uint64_t efer = read_msr(IA32_EFER_MSR);
    if ((efer & IA32_EFER_NXE) != 0) {
        nx_mask = VMM_FLAG_NO_EXECUTE;
    }

    uint64_t *pml4 = phys_to_table(pml4_phys_addr);

    /*
     * Reserve one unused higher-half PML4 slot (512 GiB window) for
     * kernel MMIO and ACPI table mappings so we never collide with
     * Limine's HHDM or the kernel image at 0xffffffff80000000.
     */
    for (size_t slot = 509; slot >= 257; slot--) {
        if ((pml4[slot] & VMM_FLAG_PRESENT) == 0) {
            next_map_virt = 0xFFFF000000000000ULL | ((uint64_t)slot << 39);
            map_limit_virt = next_map_virt + (1ULL << 39);
            vmm_ready = true;
            return true;
        }
    }

    return false;
}

bool vmm_is_initialized(void)
{
    return vmm_ready;
}

bool vmm_map_page(uint64_t virt, uint64_t phys, uint64_t flags)
{
    if (!vmm_ready) {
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

    uint64_t *pml4 = phys_to_table(pml4_phys_addr);
    uint64_t *pdpt = get_or_create_table(pml4, pml4_i);
    if (pdpt == NULL) {
        return false;
    }

    uint64_t *pd = get_or_create_table(pdpt, pdpt_i);
    if (pd == NULL) {
        return false;
    }

    uint64_t *pt = get_or_create_table(pd, pd_i);
    if (pt == NULL) {
        return false;
    }

    uint64_t sanitized_flags = flags & ~VMM_FLAG_NO_EXECUTE;
    if ((flags & VMM_FLAG_NO_EXECUTE) != 0) {
        sanitized_flags |= nx_mask;
    }

    pt[pt_i] = (phys & VMM_ADDR_MASK) | sanitized_flags | VMM_FLAG_PRESENT;
    invlpg(virt);
    return true;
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

    if (bytes > map_limit_virt - next_map_virt) {
        return NULL;
    }

    uint64_t virt_base = next_map_virt;
    next_map_virt += bytes;

    for (size_t i = 0; i < pages; i++) {
        uint64_t v = virt_base + (uint64_t)i * VMM_PAGE_SIZE;
        uint64_t p = phys_base + (uint64_t)i * VMM_PAGE_SIZE;
        if (!vmm_map_page(v, p, flags)) {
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
