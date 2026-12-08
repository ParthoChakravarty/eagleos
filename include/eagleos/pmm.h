#ifndef EAGLEOS_PMM_H
#define EAGLEOS_PMM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <limine.h>

#define PMM_PAGE_SIZE 4096ULL

struct pmm_memmap_summary {
    uint64_t usable_bytes;
    uint64_t bootloader_reclaimable_bytes;
    uint64_t acpi_reclaimable_bytes;
    uint64_t acpi_nvs_bytes;
    uint64_t kernel_and_modules_bytes;
    uint64_t framebuffer_bytes;
    uint64_t reserved_bytes;
    uint64_t bad_memory_bytes;
    uint64_t total_reported_bytes;
    uint64_t region_count;
};

bool pmm_init(struct limine_memmap_response *memory_map, uint64_t hhdm_offset);
void *pmm_alloc_page(void);
void *pmm_alloc_contiguous_low32(size_t page_count);
void pmm_free_contiguous(void *base, size_t page_count);
bool pmm_ref_phys(uint64_t physical_address);
uint16_t pmm_get_refcount(uint64_t physical_address);
bool pmm_free_page(void *page);
uint64_t pmm_total_pages(void);
uint64_t pmm_free_pages(void);
uint64_t pmm_hhdm_offset(void);
uint64_t pmm_virt_to_phys(const void *virtual_address);
void *pmm_phys_to_virt(uint64_t physical_address);
bool pmm_get_memmap_summary(struct pmm_memmap_summary *out);
bool pmm_is_initialized(void);

#endif
