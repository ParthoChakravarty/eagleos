#include <eagleos/heap.h>
#include <eagleos/panic.h>
#include <eagleos/pmm.h>
#include <eagleos/spinlock.h>
#include <eagleos/string.h>
#include <eagleos/vmm.h>

#include <stddef.h>
#include <stdint.h>

#define HEAP_MAGIC_FREE    0x4541474652454521ULL
#define HEAP_MAGIC_USED    0x4541475553454421ULL
#define HEAP_ALIGN         16U
#define HEAP_INITIAL_PAGES 16U                   /* 64 KiB */
#define HEAP_GROW_MIN      (64U * 1024U)         /* 64 KiB */
#define HEAP_MAX_BYTES     (64ULL * 1024ULL * 1024ULL)

struct heap_block {
    uint64_t magic;
    size_t size;
    struct heap_block *prev;
    struct heap_block *next;
};

_Static_assert(sizeof(struct heap_block) == 32U, "heap_block must stay 16-byte aligned");

static spinlock_t heap_lock = SPINLOCK_INIT;
static uint64_t heap_start;
static uint64_t heap_end;
static uint64_t heap_cap;
static struct heap_block *heap_head;
static struct heap_block *heap_tail;
static bool heap_ready;

static size_t align_up(size_t value, size_t alignment)
{
    return (value + (alignment - 1U)) & ~(alignment - 1U);
}

static bool map_heap_pages(uint64_t virt_start, size_t page_count)
{
    for (size_t i = 0; i < page_count; i++) {
        void *page = pmm_alloc_page();
        if (page == NULL) {
            for (size_t j = 0; j < i; j++) {
                uint64_t phys = 0;
                uint64_t v = virt_start + (uint64_t)j * VMM_PAGE_SIZE;
                if (vmm_unmap_page(v, &phys)) {
                    void *pvirt = pmm_phys_to_virt(phys);
                    if (pvirt != NULL) {
                        (void)pmm_free_page(pvirt);
                    }
                }
            }
            return false;
        }

        uint64_t phys = pmm_virt_to_phys(page);
        uint64_t v = virt_start + (uint64_t)i * VMM_PAGE_SIZE;
        if (!vmm_map_page(v, phys, VMM_FLAG_WRITABLE | VMM_FLAG_NO_EXECUTE)) {
            (void)pmm_free_page(page);
            for (size_t j = 0; j < i; j++) {
                uint64_t old_phys = 0;
                uint64_t old_v = virt_start + (uint64_t)j * VMM_PAGE_SIZE;
                if (vmm_unmap_page(old_v, &old_phys)) {
                    void *pvirt = pmm_phys_to_virt(old_phys);
                    if (pvirt != NULL) {
                        (void)pmm_free_page(pvirt);
                    }
                }
            }
            return false;
        }
    }

    return true;
}

static struct heap_block *expand_heap_locked(size_t min_payload)
{
    size_t needed = min_payload + sizeof(struct heap_block);
    if (needed < HEAP_GROW_MIN) {
        needed = HEAP_GROW_MIN;
    }

    size_t bytes = align_up(needed, (size_t)VMM_PAGE_SIZE);
    if ((uint64_t)bytes > heap_cap - heap_end) {
        return NULL;
    }

    size_t pages = bytes / (size_t)VMM_PAGE_SIZE;
    uint64_t new_virt = heap_end;
    if (!map_heap_pages(new_virt, pages)) {
        return NULL;
    }

    heap_end += (uint64_t)bytes;

    if (heap_tail != NULL && heap_tail->magic == HEAP_MAGIC_FREE) {
        heap_tail->size += bytes;
        return heap_tail;
    }

    struct heap_block *block = (struct heap_block *)(uintptr_t)new_virt;
    block->magic = HEAP_MAGIC_FREE;
    block->size = bytes - sizeof(struct heap_block);
    block->prev = heap_tail;
    block->next = NULL;

    if (heap_tail != NULL) {
        heap_tail->next = block;
    } else {
        heap_head = block;
    }
    heap_tail = block;
    return block;
}

static void split_block_locked(struct heap_block *block, size_t requested)
{
    size_t min_split = requested + sizeof(struct heap_block) + HEAP_ALIGN;
    if (block->size < min_split) {
        return;
    }

    uint8_t *base = (uint8_t *)block;
    struct heap_block *remainder =
        (struct heap_block *)(base + sizeof(struct heap_block) + requested);

    remainder->magic = HEAP_MAGIC_FREE;
    remainder->size = block->size - requested - sizeof(struct heap_block);
    remainder->prev = block;
    remainder->next = block->next;

    if (block->next != NULL) {
        block->next->prev = remainder;
    } else {
        heap_tail = remainder;
    }

    block->next = remainder;
    block->size = requested;

    /* Coalesce new free tail with an adjacent free next block if present. */
    if (remainder->next != NULL && remainder->next->magic == HEAP_MAGIC_FREE) {
        struct heap_block *next = remainder->next;
        remainder->size += sizeof(struct heap_block) + next->size;
        remainder->next = next->next;
        if (next->next != NULL) {
            next->next->prev = remainder;
        } else {
            heap_tail = remainder;
        }
        next->magic = 0;
    }
}

static struct heap_block *validate_user_ptr_locked(void *ptr)
{
    uint64_t addr = (uint64_t)(uintptr_t)ptr;
    if (addr < heap_start + sizeof(struct heap_block) ||
        addr >= heap_end ||
        (addr & (HEAP_ALIGN - 1U)) != 0) {
        PANIC("Invalid pointer passed to kernel heap");
    }

    struct heap_block *block =
        (struct heap_block *)(uintptr_t)(addr - sizeof(struct heap_block));

    if (block->magic == HEAP_MAGIC_FREE) {
        PANIC("Kernel heap double-free detected");
    }
    if (block->magic != HEAP_MAGIC_USED) {
        PANIC("Kernel heap header corruption detected");
    }

    return block;
}

bool heap_init(void)
{
    spinlock_init(&heap_lock);
    heap_ready = false;
    heap_head = NULL;
    heap_tail = NULL;

    if (!vmm_is_initialized()) {
        return false;
    }

    uint64_t base = vmm_heap_base();
    uint64_t limit = vmm_heap_limit();
    if (base == 0 || limit <= base) {
        return false;
    }

    uint64_t region_size = limit - base;
    uint64_t max_bytes = (region_size < HEAP_MAX_BYTES) ? region_size : HEAP_MAX_BYTES;
    uint64_t initial_bytes = (uint64_t)HEAP_INITIAL_PAGES * VMM_PAGE_SIZE;

    if (max_bytes < initial_bytes) {
        return false;
    }

    if (!map_heap_pages(base, HEAP_INITIAL_PAGES)) {
        return false;
    }

    heap_start = base;
    heap_end = base + initial_bytes;
    heap_cap = base + max_bytes;

    struct heap_block *first = (struct heap_block *)(uintptr_t)heap_start;
    first->magic = HEAP_MAGIC_FREE;
    first->size = (size_t)initial_bytes - sizeof(struct heap_block);
    first->prev = NULL;
    first->next = NULL;

    heap_head = first;
    heap_tail = first;
    heap_ready = true;
    return true;
}

bool heap_is_initialized(void)
{
    return heap_ready;
}

void *kmalloc(size_t size)
{
    if (!heap_ready || size == 0) {
        return NULL;
    }

    if (size > SIZE_MAX - (HEAP_ALIGN + sizeof(struct heap_block))) {
        return NULL;
    }

    size_t aligned = align_up(size, HEAP_ALIGN);
    uint64_t flags = spinlock_irq_save(&heap_lock);

    struct heap_block *chosen = NULL;
    for (struct heap_block *cur = heap_head; cur != NULL; cur = cur->next) {
        if (cur->magic != HEAP_MAGIC_FREE && cur->magic != HEAP_MAGIC_USED) {
            spinlock_irq_restore(&heap_lock, flags);
            PANIC("Kernel heap corruption during kmalloc");
        }
        if (cur->magic == HEAP_MAGIC_FREE && cur->size >= aligned) {
            chosen = cur;
            break;
        }
    }

    if (chosen == NULL) {
        chosen = expand_heap_locked(aligned);
        if (chosen == NULL) {
            spinlock_irq_restore(&heap_lock, flags);
            return NULL;
        }
    }

    split_block_locked(chosen, aligned);
    chosen->magic = HEAP_MAGIC_USED;

    void *result = (uint8_t *)chosen + sizeof(struct heap_block);
    spinlock_irq_restore(&heap_lock, flags);
    return result;
}

void *kcalloc(size_t count, size_t size)
{
    if (count == 0 || size == 0) {
        return NULL;
    }
    if (count > SIZE_MAX / size) {
        return NULL;
    }

    size_t total = count * size;
    void *ptr = kmalloc(total);
    if (ptr != NULL) {
        memset(ptr, 0, total);
    }
    return ptr;
}

void kfree(void *ptr)
{
    if (ptr == NULL) {
        return;
    }
    if (!heap_ready) {
        PANIC("kfree called before heap_init");
    }

    uint64_t flags = spinlock_irq_save(&heap_lock);
    struct heap_block *block = validate_user_ptr_locked(ptr);
    block->magic = HEAP_MAGIC_FREE;

    /* Forward coalesce. */
    if (block->next != NULL && block->next->magic == HEAP_MAGIC_FREE) {
        struct heap_block *next = block->next;
        block->size += sizeof(struct heap_block) + next->size;
        block->next = next->next;
        if (next->next != NULL) {
            next->next->prev = block;
        } else {
            heap_tail = block;
        }
        next->magic = 0;
    }

    /* Backward coalesce. */
    if (block->prev != NULL && block->prev->magic == HEAP_MAGIC_FREE) {
        struct heap_block *prev = block->prev;
        prev->size += sizeof(struct heap_block) + block->size;
        prev->next = block->next;
        if (block->next != NULL) {
            block->next->prev = prev;
        } else {
            heap_tail = prev;
        }
        block->magic = 0;
    }

    spinlock_irq_restore(&heap_lock, flags);
}

void *krealloc(void *ptr, size_t new_size)
{
    if (ptr == NULL) {
        return kmalloc(new_size);
    }
    if (new_size == 0) {
        kfree(ptr);
        return NULL;
    }
    if (!heap_ready) {
        return NULL;
    }
    if (new_size > SIZE_MAX - (HEAP_ALIGN + sizeof(struct heap_block))) {
        return NULL;
    }

    size_t aligned = align_up(new_size, HEAP_ALIGN);
    uint64_t flags = spinlock_irq_save(&heap_lock);
    struct heap_block *block = validate_user_ptr_locked(ptr);

    if (block->size >= aligned) {
        split_block_locked(block, aligned);
        spinlock_irq_restore(&heap_lock, flags);
        return ptr;
    }

    /* Try in-place expansion into an immediately following free block. */
    if (block->next != NULL && block->next->magic == HEAP_MAGIC_FREE) {
        size_t combined = block->size + sizeof(struct heap_block) + block->next->size;
        if (combined >= aligned) {
            struct heap_block *next = block->next;
            block->size = combined;
            block->next = next->next;
            if (next->next != NULL) {
                next->next->prev = block;
            } else {
                heap_tail = block;
            }
            next->magic = 0;
            split_block_locked(block, aligned);
            spinlock_irq_restore(&heap_lock, flags);
            return ptr;
        }
    }

    size_t old_size = block->size;
    spinlock_irq_restore(&heap_lock, flags);

    void *fresh = kmalloc(new_size);
    if (fresh == NULL) {
        return NULL;
    }

    size_t copy_bytes = (old_size < new_size) ? old_size : new_size;
    memcpy(fresh, ptr, copy_bytes);
    kfree(ptr);
    return fresh;
}

bool heap_get_stats(struct heap_stats *out)
{
    if (!heap_ready || out == NULL) {
        return false;
    }

    uint64_t flags = spinlock_irq_save(&heap_lock);

    struct heap_stats stats;
    memset(&stats, 0, sizeof(stats));
    stats.mapped_bytes = (size_t)(heap_end - heap_start);

    for (struct heap_block *cur = heap_head; cur != NULL; cur = cur->next) {
        stats.block_count++;
        if (cur->magic == HEAP_MAGIC_USED) {
            stats.used_bytes += cur->size;
            stats.active_allocations++;
        } else if (cur->magic == HEAP_MAGIC_FREE) {
            stats.free_bytes += cur->size;
        }
    }

    spinlock_irq_restore(&heap_lock, flags);
    *out = stats;
    return true;
}

bool heap_validate(void)
{
    if (!heap_ready) {
        return false;
    }

    uint64_t flags = spinlock_irq_save(&heap_lock);

    size_t accounted = 0;
    struct heap_block *prev = NULL;
    uint64_t expected_addr = heap_start;

    for (struct heap_block *cur = heap_head; cur != NULL; cur = cur->next) {
        if ((uint64_t)(uintptr_t)cur != expected_addr) {
            spinlock_irq_restore(&heap_lock, flags);
            return false;
        }
        if (cur->magic != HEAP_MAGIC_FREE && cur->magic != HEAP_MAGIC_USED) {
            spinlock_irq_restore(&heap_lock, flags);
            return false;
        }
        if (cur->prev != prev) {
            spinlock_irq_restore(&heap_lock, flags);
            return false;
        }
        if (prev != NULL && prev->magic == HEAP_MAGIC_FREE &&
            cur->magic == HEAP_MAGIC_FREE) {
            /* Adjacent free blocks should always be coalesced. */
            spinlock_irq_restore(&heap_lock, flags);
            return false;
        }

        size_t step = sizeof(struct heap_block) + cur->size;
        accounted += step;
        expected_addr += (uint64_t)step;
        prev = cur;
    }

    bool ok = (prev == heap_tail) &&
              (expected_addr == heap_end) &&
              (accounted == (size_t)(heap_end - heap_start));

    spinlock_irq_restore(&heap_lock, flags);
    return ok;
}
