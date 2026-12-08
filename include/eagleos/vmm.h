#ifndef EAGLEOS_VMM_H
#define EAGLEOS_VMM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define VMM_FLAG_PRESENT       (1ULL << 0)
#define VMM_FLAG_WRITABLE      (1ULL << 1)
#define VMM_FLAG_USER          (1ULL << 2)
#define VMM_FLAG_WRITE_THROUGH (1ULL << 3)
#define VMM_FLAG_CACHE_DISABLE (1ULL << 4)
#define VMM_FLAG_NO_EXECUTE    (1ULL << 63)

bool vmm_init(uint64_t hhdm_offset);
bool vmm_is_initialized(void);
bool vmm_map_page(uint64_t virt, uint64_t phys, uint64_t flags);
void *vmm_map_physical(uint64_t phys, size_t size, uint64_t flags);
void *vmm_map_mmio(uint64_t phys, size_t size);
void *vmm_map_ro(uint64_t phys, size_t size);

#endif
