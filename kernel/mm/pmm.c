#include <eagleos/pmm.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>

#include <stddef.h>

#define PMM_MAX_PHYS_LIMIT (512ULL * 1024ULL * 1024ULL * 1024ULL)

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

static uint8_t *free_bitmap;
static uint64_t bitmap_page_count;
static uint64_t bitmap_phys_start;
static uint64_t bitmap_phys_end;
static bool initialized;

static inline bool bitmap_test(uint64_t page_index)
{
    return (free_bitmap[page_index >> 3] & (uint8_t)(1U << (page_index & 7U))) != 0U;
}

static inline void bitmap_set(uint64_t page_index)
{
    free_bitmap[page_index >> 3] |= (uint8_t)(1U << (page_index & 7U));
}

static inline void bitmap_clear(uint64_t page_index)
{
    free_bitmap[page_index >> 3] &= (uint8_t)~(1U << (page_index & 7U));
}

static bool is_usable_physical_page(uint64_t address)
{
    if (active_map == NULL || active_map->entries == NULL) {
        return false;
    }

    if (address >= bitmap_phys_start && address < bitmap_phys_end) {
        return false;
    }

    for (uint64_t i = 0; i < active_map->entry_count; i++) {
        const struct limine_memmap_entry *entry = active_map->entries[i];

        if (entry == NULL || entry->type != LIMINE_MEMMAP_USABLE ||
            entry->length > UINT64_MAX - entry->base) {
            continue;
        }

        uint64_t end = entry->base + entry->length;
        if (end - entry->base < PMM_PAGE_SIZE) {
            continue;
        }
        if (address >= entry->base && address <= end - PMM_PAGE_SIZE) {
            return true;
        }
    }

    return false;
}

bool pmm_init(struct limine_memmap_response *memory_map, uint64_t hhdm_offset)
{
    spinlock_init(&pmm_lock);
    free_list = NULL;
    active_map = NULL;
    memset(&memmap_summary, 0, sizeof(memmap_summary));
    direct_map_offset = hhdm_offset;
    total_pages = 0;
    available_pages = 0;
    free_bitmap = NULL;
    bitmap_page_count = 0;
    bitmap_phys_start = 0;
    bitmap_phys_end = 0;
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
        if (entry == NULL) {
            continue;
        }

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

        uint64_t end = (entry->base + entry->length) & ~(PMM_PAGE_SIZE - 1);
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

    bitmap_page_count = highest_usable_end / PMM_PAGE_SIZE;
    uint64_t bitmap_bytes = (bitmap_page_count + 7ULL) / 8ULL;
    uint64_t bitmap_region_bytes =
        (bitmap_bytes + PMM_PAGE_SIZE - 1ULL) & ~(PMM_PAGE_SIZE - 1ULL);

    for (uint64_t i = 0; i < memory_map->entry_count; i++) {
        const struct limine_memmap_entry *entry = memory_map->entries[i];
        if (entry == NULL || entry->type != LIMINE_MEMMAP_USABLE ||
            entry->length > UINT64_MAX - entry->base) {
            continue;
        }

        uint64_t start = entry->base;
        if (start > UINT64_MAX - (PMM_PAGE_SIZE - 1ULL)) {
            continue;
        }
        start = (start + PMM_PAGE_SIZE - 1ULL) & ~(PMM_PAGE_SIZE - 1ULL);
        uint64_t end = (entry->base + entry->length) & ~(PMM_PAGE_SIZE - 1ULL);

        if (end > start && (end - start) >= bitmap_region_bytes &&
            start <= UINT64_MAX - direct_map_offset) {
            bitmap_phys_start = start;
            bitmap_phys_end = start + bitmap_region_bytes;
            free_bitmap = (uint8_t *)(uintptr_t)(direct_map_offset + bitmap_phys_start);
            memset(free_bitmap, 0, (size_t)bitmap_region_bytes);
            break;
        }
    }

    if (free_bitmap == NULL) {
        return false;
    }

    for (uint64_t i = 0; i < memory_map->entry_count; i++) {
        const struct limine_memmap_entry *entry = memory_map->entries[i];

        if (entry == NULL || entry->type != LIMINE_MEMMAP_USABLE ||
            entry->length > UINT64_MAX - entry->base) {
            continue;
        }

        uint64_t start = entry->base;
        if (start > UINT64_MAX - (PMM_PAGE_SIZE - 1ULL)) {
            continue;
        }
        start = (start + PMM_PAGE_SIZE - 1ULL) & ~(PMM_PAGE_SIZE - 1ULL);

        uint64_t end = (entry->base + entry->length) & ~(PMM_PAGE_SIZE - 1ULL);
        if (end > highest_usable_end) {
            end = highest_usable_end;
        }
        if (end <= start || end - start < PMM_PAGE_SIZE) {
            continue;
        }

        for (uint64_t physical = start; physical < end; physical += PMM_PAGE_SIZE) {
            if (physical >= bitmap_phys_start && physical < bitmap_phys_end) {
                continue;
            }
            if (physical > UINT64_MAX - direct_map_offset) {
                continue;
            }

            uint64_t page_index = physical / PMM_PAGE_SIZE;
            if (page_index >= bitmap_page_count || bitmap_test(page_index)) {
                continue;
            }

            struct free_page *page =
                (struct free_page *)(uintptr_t)(direct_map_offset + physical);
            page->next = free_list;
            free_list = page;
            bitmap_set(page_index);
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
    bitmap_clear(physical / PMM_PAGE_SIZE);
    available_pages--;

    spinlock_irq_restore(&pmm_lock, flags);

    memset(page, 0, PMM_PAGE_SIZE);
    return page;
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
    if ((physical & (PMM_PAGE_SIZE - 1ULL)) != 0 ||
        !is_usable_physical_page(physical)) {
        return false;
    }

    uint64_t page_index = physical / PMM_PAGE_SIZE;
    if (page_index >= bitmap_page_count) {
        return false;
    }

    uint64_t flags = spinlock_irq_save(&pmm_lock);

    if (bitmap_test(page_index)) {
        spinlock_irq_restore(&pmm_lock, flags);
        return false;
    }

    struct free_page *page = (struct free_page *)address;
    page->next = free_list;
    free_list = page;
    bitmap_set(page_index);
    available_pages++;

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

uint64_t pmm_hhdm_offset(void)
{
    return direct_map_offset;
}

uint64_t pmm_virt_to_phys(const void *virtual_address)
{
    uint64_t addr = (uint64_t)(uintptr_t)virtual_address;
    if (!initialized || addr < direct_map_offset) {
        return 0;
    }
    return addr - direct_map_offset;
}

void *pmm_phys_to_virt(uint64_t physical_address)
{
    if (!initialized || physical_address > UINT64_MAX - direct_map_offset) {
        return NULL;
    }
    return (void *)(uintptr_t)(direct_map_offset + physical_address);
}

bool pmm_get_memmap_summary(struct pmm_memmap_summary *out)
{
    if (!initialized || out == NULL) {
        return false;
    }
    *out = memmap_summary;
    return true;
}

bool pmm_is_initialized(void)
{
    return initialized;
}
