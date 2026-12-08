#include <eagleos_user.h>

struct ublock {
    size_t size;
    uint32_t is_free;
    uint32_t pad;
    struct ublock *next;
};

static struct ublock *uheap_head = NULL;

static size_t align16(size_t n) { return (n + 15U) & ~15U; }

void *malloc(size_t size)
{
    if (size == 0) { return NULL; }
    size = align16(size);

    struct ublock *prev = NULL;
    for (struct ublock *cur = uheap_head; cur != NULL; cur = cur->next) {
        if (cur->is_free && cur->size >= size) {
            if (cur->size >= size + sizeof(struct ublock) + 16U) {
                struct ublock *rem =
                    (struct ublock *)((uint8_t *)(cur + 1) + size);
                rem->size = cur->size - size - sizeof(struct ublock);
                rem->is_free = 1U;
                rem->next = cur->next;
                cur->size = size;
                cur->next = rem;
            }
            cur->is_free = 0U;
            return (void *)(cur + 1);
        }
        prev = cur;
    }

    uintptr_t cur_brk = (uintptr_t)sys_brk(NULL);
    if (cur_brk == 0) { return NULL; }
    uintptr_t aligned_brk = (cur_brk + 15U) & ~(uintptr_t)15U;
    size_t total = sizeof(struct ublock) + size;
    uintptr_t new_brk = aligned_brk + total;
    uintptr_t got = (uintptr_t)sys_brk((void *)new_brk);
    if (got < new_brk) { return NULL; }

    struct ublock *blk = (struct ublock *)aligned_brk;
    blk->size = size;
    blk->is_free = 0U;
    blk->next = NULL;

    if (prev != NULL) { prev->next = blk; }
    else { uheap_head = blk; }

    return (void *)(blk + 1);
}

void *calloc(size_t count, size_t size)
{
    if (count == 0 || size == 0 || count > SIZE_MAX / size) { return NULL; }
    size_t total = count * size;
    void *p = malloc(total);
    if (p != NULL) { memset(p, 0, total); }
    return p;
}

void free(void *ptr)
{
    if (ptr == NULL) { return; }
    struct ublock *blk = ((struct ublock *)ptr) - 1;
    blk->is_free = 1U;

    /* Forward coalesce. */
    while (blk->next != NULL && blk->next->is_free &&
           (uint8_t *)(blk + 1) + blk->size == (uint8_t *)blk->next) {
        blk->size += sizeof(struct ublock) + blk->next->size;
        blk->next = blk->next->next;
    }
}
