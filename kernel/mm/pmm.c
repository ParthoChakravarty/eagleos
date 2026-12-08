#include <eagleos/pmm.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>

#include <stddef.h>

/* Cap managed physical span at 64 GiB (32 MiB refcount table max). */
#define PMM_MAX_PHYS_LIMIT (64ULL * 1024ULL * 1024ULL * 1024ULL)
#define PMM_REF_RESERVED   0xFFFFU

struct free_page {
    struct free_page *next;
};

static spinlock_t pmm_lock = SPINLOCK_INIT;
static struct free_page *free_list;
static struct limine_memmap_response *active_map;
static struct pmm_memmap_summary memmap_summary;
static uint64_t direct_map_offset;
static uint64_t total_pages;
static uint64_t available_pages;

/*
 * Per-page 16-bit reference count array:
 *   0             -> page is currently free (on free_list)
 *   1..65534      -> allocated; shared by refcount owners (supports CoW)
 *   PMM_REF_RESERVED (0xFFFF) -> non-usable / metadata page
 */
static uint16_t *page_refs;
static uint64_t ref_page_count;
static uint64_t ref_phys_start;
static uint64_t ref_phys_end;
static bool initialized;

bool pmm_init(struct limine_memmap_response *memory_map, uint64_t hhdm_offset)
{
    spinlock_init(&pmm_lock);
    free_list = NULL;
    active_map = NULL;
    memset(&memmap_summary, 0, sizeof(memmap_summary));
    direct_map_offset = hhdm_offset;
    total_pages = 0;
    available_pages = 0;
    page_refs = NULL;
    ref_page_count = 0;
    ref_phys_start = 0;
    ref_phys_end = 0;
    initialized = false;

    if (memory_map == NULL || memory_map->entries == NULL ||
        memory_map->entry_count == 0 || hhdm_offset == 0) {
        return false;
    }

    active_map = memory_map;
    memmap_summary.region_count = memory_map->entry_count;

    uint64_t highest_usable_end = 0;

    for (uint64_t i = 0; i < memory_map->entry_count; i++) {
        const struct limine_memmap_entry *entry = memory_map->entries[i];
        if (entry == NULL) { continue; }

        memmap_summary.total_reported_bytes += entry->length;
        switch (entry->type) {
            case LIMINE_MEMMAP_USABLE:
                memmap_summary.usable_bytes += entry->length;
                break;
            case LIMINE_MEMMAP_BOOTLOADER_RECLAIMABLE:
                memmap_summary.bootloader_reclaimable_bytes += entry->length;
                break;
            case LIMINE_MEMMAP_ACPI_RECLAIMABLE:
                memmap_summary.acpi_reclaimable_bytes += entry->length;
                break;
            case LIMINE_MEMMAP_ACPI_NVS:
                memmap_summary.acpi_nvs_bytes += entry->length;
                break;
            case LIMINE_MEMMAP_EXECUTABLE_AND_MODULES:
                memmap_summary.kernel_and_modules_bytes += entry->length;
                break;
            case LIMINE_MEMMAP_FRAMEBUFFER:
                memmap_summary.framebuffer_bytes += entry->length;
                break;
            case LIMINE_MEMMAP_BAD_MEMORY:
                memmap_summary.bad_memory_bytes += entry->length;
                break;
            default:
                memmap_summary.reserved_bytes += entry->length;
                break;
        }

        if (entry->type != LIMINE_MEMMAP_USABLE ||
            entry->length > UINT64_MAX - entry->base) {
            continue;
        }

        uint64_t end = (entry->base + entry->length) & ~(PMM_PAGE_SIZE - 1ULL);
        if (end > PMM_MAX_PHYS_LIMIT) {
            end = PMM_MAX_PHYS_LIMIT;
        }
        if (end > highest_usable_end) {
            highest_usable_end = end;
        }
    }

    if (highest_usable_end < PMM_PAGE_SIZE) {
        return false;
    }

    ref_page_count = highest_usable_end / PMM_PAGE_SIZE;
    uint64_t table_bytes = ref_page_count * sizeof(uint16_t);
    uint64_t table_region_bytes =
        (table_bytes + PMM_PAGE_SIZE - 1ULL) & ~(PMM_PAGE_SIZE - 1ULL);

    for (uint64_t i = 0; i < memory_map->entry_count; i++) {
        const struct limine_memmap_entry *entry = memory_map->entries[i];
        if (entry == NULL || entry->type != LIMINE_MEMMAP_USABLE ||
            entry->length > UINT64_MAX - entry->base) {
            continue;
        }

        uint64_t start = entry->base;
        if (start > UINT64_MAX - (PMM_PAGE_SIZE - 1ULL)) { continue; }
        start = (start + PMM_PAGE_SIZE - 1ULL) & ~(PMM_PAGE_SIZE - 1ULL);
        uint64_t end = (entry->base + entry->length) & ~(PMM_PAGE_SIZE - 1ULL);

        if (end > start && (end - start) >= table_region_bytes &&
            start <= UINT64_MAX - direct_map_offset) {
            ref_phys_start = start;
            ref_phys_end = start + table_region_bytes;
            page_refs = (uint16_t *)(uintptr_t)(direct_map_offset + ref_phys_start);
            /* Mark everything reserved (0xFFFF) initially. */
            memset(page_refs, 0xFF, (size_t)table_region_bytes);
            break;
        }
    }

    if (page_refs == NULL) {
        return false;
    }

    for (uint64_t i = 0; i < memory_map->entry_count; i++) {
        const struct limine_memmap_entry *entry = memory_map->entries[i];
        if (entry == NULL || entry->type != LIMINE_MEMMAP_USABLE ||
            entry->length > UINT64_MAX - entry->base) {
            continue;
        }

        uint64_t start = entry->base;
        if (start > UINT64_MAX - (PMM_PAGE_SIZE - 1ULL)) { continue; }
        start = (start + PMM_PAGE_SIZE - 1ULL) & ~(PMM_PAGE_SIZE - 1ULL);

        uint64_t end = (entry->base + entry->length) & ~(PMM_PAGE_SIZE - 1ULL);
        if (end > highest_usable_end) { end = highest_usable_end; }
        if (end <= start || end - start < PMM_PAGE_SIZE) { continue; }

        for (uint64_t physical = start; physical < end; physical += PMM_PAGE_SIZE) {
            if (physical >= ref_phys_start && physical < ref_phys_end) {
                continue;
            }
            if (physical > UINT64_MAX - direct_map_offset) {
                continue;
            }

            uint64_t idx = physical / PMM_PAGE_SIZE;
            if (idx >= ref_page_count || page_refs[idx] == 0U) {
                continue;
            }

            struct free_page *page =
                (struct free_page *)(uintptr_t)(direct_map_offset + physical);
            page->next = free_list;
            free_list = page;
            page_refs[idx] = 0U;
            total_pages++;
            available_pages++;
        }
    }

    initialized = (free_list != NULL);
    return initialized;
}

void *pmm_alloc_page(void)
{
    uint64_t flags = spinlock_irq_save(&pmm_lock);
    if (!initialized || free_list == NULL) {
        spinlock_irq_restore(&pmm_lock, flags);
        return NULL;
    }

    struct free_page *page = free_list;
    free_list = page->next;
    uint64_t physical = (uint64_t)(uintptr_t)page - direct_map_offset;
    page_refs[physical / PMM_PAGE_SIZE] = 1U;
    available_pages--;

    spinlock_irq_restore(&pmm_lock, flags);

    memset(page, 0, PMM_PAGE_SIZE);
    return page;
}

void *pmm_alloc_contiguous_low32(size_t page_count)
{
    if (!initialized || page_count == 0) {
        return NULL;
    }

    uint64_t max_pages = (0x100000000ULL / PMM_PAGE_SIZE);
    if (max_pages > ref_page_count) {
        max_pages = ref_page_count;
    }
    if (page_count > (size_t)max_pages) {
        return NULL;
    }

    uint64_t flags = spinlock_irq_save(&pmm_lock);

    /* Find a contiguous run of free pages (refcount == 0) below 4 GiB. */
    uint64_t run_start = 0;
    size_t run_len = 0;
    bool found = false;

    for (uint64_t idx = 16ULL; idx < max_pages; idx++) {
        if (page_refs[idx] == 0U) {
            if (run_len == 0) {
                run_start = idx;
            }
            run_len++;
            if (run_len == page_count) {
                found = true;
                break;
            }
        } else {
            run_len = 0;
        }
    }

    if (!found) {
        spinlock_irq_restore(&pmm_lock, flags);
        return NULL;
    }

    uint64_t run_end = run_start + (uint64_t)page_count;

    /* Mark all pages in the run allocated and unlink them from free_list. */
    for (uint64_t idx = run_start; idx < run_end; idx++) {
        page_refs[idx] = 1U;
    }

    struct free_page **pp = &free_list;
    size_t removed = 0;
    while (*pp != NULL && removed < page_count) {
        uint64_t phys = (uint64_t)(uintptr_t)(*pp) - direct_map_offset;
        uint64_t idx = phys / PMM_PAGE_SIZE;
        if (idx >= run_start && idx < run_end) {
            *pp = (*pp)->next;
            removed++;
        } else {
            pp = &(*pp)->next;
        }
    }

    available_pages -= (uint64_t)removed;
    spinlock_irq_restore(&pmm_lock, flags);

    void *virt = (void *)(uintptr_t)(direct_map_offset + run_start * PMM_PAGE_SIZE);
    memset(virt, 0, page_count * PMM_PAGE_SIZE);
    return virt;
}

void pmm_free_contiguous(void *base, size_t page_count)
{
    if (base == NULL || page_count == 0) {
        return;
    }
    uint8_t *p = (uint8_t *)base;
    for (size_t i = 0; i < page_count; i++) {
        (void)pmm_free_page(p + i * PMM_PAGE_SIZE);
    }
}

bool pmm_ref_phys(uint64_t physical_address)
{
    if (!initialized || (physical_address & (PMM_PAGE_SIZE - 1ULL)) != 0) {
        return false;
    }

    uint64_t idx = physical_address / PMM_PAGE_SIZE;
    if (idx >= ref_page_count) {
        return false;
    }

    uint64_t flags = spinlock_irq_save(&pmm_lock);
    uint16_t cur = page_refs[idx];
    if (cur == 0U || cur >= (PMM_REF_RESERVED - 1U)) {
        spinlock_irq_restore(&pmm_lock, flags);
        return false;
    }
    page_refs[idx] = (uint16_t)(cur + 1U);
    spinlock_irq_restore(&pmm_lock, flags);
    return true;
}

uint16_t pmm_get_refcount(uint64_t physical_address)
{
    if (!initialized || (physical_address & (PMM_PAGE_SIZE - 1ULL)) != 0) {
        return 0U;
    }

    uint64_t idx = physical_address / PMM_PAGE_SIZE;
    if (idx >= ref_page_count) {
        return 0U;
    }

    uint64_t flags = spinlock_irq_save(&pmm_lock);
    uint16_t val = page_refs[idx];
    spinlock_irq_restore(&pmm_lock, flags);
    return (val == PMM_REF_RESERVED) ? 0U : val;
}

bool pmm_free_page(void *address)
{
    if (!initialized || address == NULL) {
        return false;
    }

    uint64_t virtual_address = (uint64_t)(uintptr_t)address;
    if (virtual_address < direct_map_offset) {
        return false;
    }

    uint64_t physical = virtual_address - direct_map_offset;
    if ((physical & (PMM_PAGE_SIZE - 1ULL)) != 0) {
        return false;
    }

    uint64_t idx = physical / PMM_PAGE_SIZE;
    if (idx >= ref_page_count) {
        return false;
    }

    uint64_t flags = spinlock_irq_save(&pmm_lock);
    uint16_t cur = page_refs[idx];
    if (cur == 0U || cur == PMM_REF_RESERVED) {
        spinlock_irq_restore(&pmm_lock, flags);
        return false;
    }

    cur--;
    page_refs[idx] = cur;
    if (cur == 0U) {
        struct free_page *page = (struct free_page *)address;
        page->next = free_list;
        free_list = page;
        available_pages++;
    }

    spinlock_irq_restore(&pmm_lock, flags);
    return true;
}

uint64_t pmm_total_pages(void)
{
    uint64_t flags = spinlock_irq_save(&pmm_lock);
    uint64_t value = total_pages;
    spinlock_irq_restore(&pmm_lock, flags);
    return value;
}

uint64_t pmm_free_pages(void)
{
    uint64_t flags = spinlock_irq_save(&pmm_lock);
    uint64_t value = available_pages;
    spinlock_irq_restore(&pmm_lock, flags);
    return value;
}

uint64_t pmm_hhdm_offset(void) { return direct_map_offset; }

uint64_t pmm_virt_to_phys(const void *virtual_address)
{
    uint64_t addr = (uint64_t)(uintptr_t)virtual_address;
    if (!initialized || addr < direct_map_offset) { return 0; }
    return addr - direct_map_offset;
}

void *pmm_phys_to_virt(uint64_t physical_address)
{
    if (!initialized || physical_address > UINT64_MAX - direct_map_offset) { return NULL; }
    return (void *)(uintptr_t)(direct_map_offset + physical_address);
}

bool pmm_get_memmap_summary(struct pmm_memmap_summary *out)
{
    if (!initialized || out == NULL) { return false; }
    *out = memmap_summary;
    return true;
}

bool pmm_is_initialized(void) { return initialized; }
