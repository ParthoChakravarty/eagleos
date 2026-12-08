#ifndef EAGLEOS_HEAP_H
#define EAGLEOS_HEAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct heap_stats {
    size_t mapped_bytes;
    size_t used_bytes;
    size_t free_bytes;
    size_t active_allocations;
    size_t block_count;
};

bool heap_init(void);
bool heap_is_initialized(void);

void *kmalloc(size_t size);
void *kcalloc(size_t count, size_t size);
void *krealloc(void *ptr, size_t new_size);
void kfree(void *ptr);

bool heap_get_stats(struct heap_stats *out);
bool heap_validate(void);

#endif
