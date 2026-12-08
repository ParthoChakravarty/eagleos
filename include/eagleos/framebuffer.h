#ifndef EAGLEOS_FRAMEBUFFER_H
#define EAGLEOS_FRAMEBUFFER_H

#include <stdbool.h>
#include <stdint.h>
#include <limine.h>

bool framebuffer_init(struct limine_framebuffer *fb);
bool framebuffer_is_initialized(void);

uint64_t framebuffer_get_width(void);
uint64_t framebuffer_get_height(void);

void framebuffer_clear(uint32_t rgb);

void framebuffer_fill_rect(
    uint64_t x,
    uint64_t y,
    uint64_t width,
    uint64_t height,
    uint32_t rgb
);

void framebuffer_scroll_region(
    uint64_t x,
    uint64_t y,
    uint64_t width,
    uint64_t height,
    uint64_t rows,
    uint32_t background
);

void framebuffer_draw_text(
    uint64_t x,
    uint64_t y,
    const char *text,
    uint32_t rgb,
    uint32_t scale
);

#endif
