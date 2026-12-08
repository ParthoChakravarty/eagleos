#include <eagleos/pmm.h>

#include <stddef.h>

struct free_page {
    struct free_page *next;
};

static struct free_page *free_list;
static struct limine_memmap_response *active_map;
static uint64_t direct_map_offset;
static uint64_t total_pages;
static uint64_t available_pages;
static bool initialized;

static inline uint64_t irq_save(void)
{
    uint64_t flags;
    __asm__ volatile (
        "pushfq\n\t"
        "popq %0\n\t"
        "cli"
        : "=r"(flags)
        :
        : "memory"
    );
    return flags;
}

static inline void irq_restore(uint64_t flags)
{
    if (flags & (1ULL << 9)) {
        __asm__ volatile ("sti" ::: "memory");
    }
}

static bool is_usable_physical_page(uint64_t address)
{
    if (active_map == NULL || active_map->entries == NULL) {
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
    free_list = NULL;
    active_map = NULL;
    direct_map_offset = hhdm_offset;
    total_pages = 0;
    available_pages = 0;
    initialized = false;

    if (memory_map == NULL || memory_map->entries == NULL ||
        memory_map->entry_count == 0 || hhdm_offset == 0) {
        return false;
    }

    active_map = memory_map;

    for (uint64_t i = 0; i < memory_map->entry_count; i++) {
        const struct limine_memmap_entry *entry = memory_map->entries[i];

        if (entry == NULL || entry->type != LIMINE_MEMMAP_USABLE ||
            entry->length > UINT64_MAX - entry->base) {
            continue;
        }

        uint64_t start = entry->base;
        if (start > UINT64_MAX - (PMM_PAGE_SIZE - 1)) {
            continue;
        }
        start = (start + PMM_PAGE_SIZE - 1) & ~(PMM_PAGE_SIZE - 1);

        uint64_t end = (entry->base + entry->length) & ~(PMM_PAGE_SIZE - 1);
        if (end <= start || end - start < PMM_PAGE_SIZE) {
            continue;
        }

        for (uint64_t physical = start; physical < end; physical += PMM_PAGE_SIZE) {
            if (physical > UINT64_MAX - direct_map_offset) {
                continue;
            }

            struct free_page *page =
                (struct free_page *)(uintptr_t)(direct_map_offset + physical);
            page->next = free_list;
            free_list = page;
            total_pages++;
            available_pages++;
        }
    }

    initialized = (free_list != NULL);
    return initialized;
}

void *pmm_alloc_page(void)
{
    uint64_t flags = irq_save();

    if (!initialized || free_list == NULL) {
        irq_restore(flags);
        return NULL;
    }

    struct free_page *page = free_list;
    free_list = page->next;
    available_pages--;

    irq_restore(flags);

    uint64_t *words = (uint64_t *)page;
    for (size_t i = 0; i < PMM_PAGE_SIZE / sizeof(uint64_t); i++) {
        words[i] = 0;
    }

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
    if ((physical & (PMM_PAGE_SIZE - 1)) != 0 ||
        !is_usable_physical_page(physical)) {
        return false;
    }

    uint64_t flags = irq_save();
    struct free_page *page = (struct free_page *)address;

    /* Reject a page that is already on the free list. */
    for (struct free_page *current = free_list;
         current != NULL;
         current = current->next) {
        if (current == page) {
            irq_restore(flags);
            return false;
        }
    }

    page->next = free_list;
    free_list = page;
    available_pages++;
    irq_restore(flags);
    return true;
}

uint64_t pmm_total_pages(void)
{
    return total_pages;
}

uint64_t pmm_free_pages(void)
{
    return available_pages;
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

bool pmm_is_initialized(void)
{
    return initialized;
}
