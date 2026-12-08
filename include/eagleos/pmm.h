#ifndef EAGLEOS_PMM_H
#define EAGLEOS_PMM_H

#include <stdbool.h>
#include <stdint.h>
#include <limine.h>

#define PMM_PAGE_SIZE 4096ULL

bool pmm_init(struct limine_memmap_response *memory_map, uint64_t hhdm_offset);
void *pmm_alloc_page(void);
bool pmm_free_page(void *page);
uint64_t pmm_total_pages(void);
uint64_t pmm_free_pages(void);
bool pmm_is_initialized(void);

#endif
