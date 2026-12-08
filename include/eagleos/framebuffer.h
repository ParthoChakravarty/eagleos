#ifndef EAGLEOS_FRAMEBUFFER_H
#define EAGLEOS_FRAMEBUFFER_H

#include <stdbool.h>
#include <stdint.h>
#include <limine.h>
#include <eagleos/syscall.h>

bool framebuffer_init(struct limine_framebuffer *fb);
bool framebuffer_enable_backbuffer(void);
bool framebuffer_has_backbuffer(void);

void framebuffer_clear(uint32_t rgb);

void framebuffer_fill_rect(
    uint64_t x,
    uint64_t y,
    uint64_t width,
    uint64_t height,
    uint32_t rgb
);

void framebuffer_draw_text(
    uint64_t x,
    uint64_t y,
    const char *text,
    uint32_t rgb,
    uint32_t scale
);

void framebuffer_draw_glyph_aa(
    uint64_t x,
    uint64_t y,
    uint32_t codepoint,
    uint32_t fg_rgb,
    uint32_t bg_rgb
);

uint32_t framebuffer_font_width(void);
uint32_t framebuffer_font_height(void);

bool framebuffer_is_initialized(void);
uint64_t framebuffer_get_width(void);
uint64_t framebuffer_get_height(void);
uint64_t framebuffer_get_phys_base(void);
uint64_t framebuffer_get_size_bytes(void);
bool framebuffer_get_info(struct eagleos_fb_info *out);
void framebuffer_refresh_from_backbuffer(void);

void framebuffer_scroll_region(
    uint64_t x,
    uint64_t y,
    uint64_t width,
    uint64_t height,
    uint64_t rows,
    uint32_t background
);

#endif
