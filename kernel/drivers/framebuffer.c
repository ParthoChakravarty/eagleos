#include "console_font.h"
#include <eagleos/framebuffer.h>
#include <eagleos/heap.h>
#include <eagleos/string.h>
#include <eagleos/vmm.h>

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define FONT_WIDTH  5
#define FONT_HEIGHT 7

struct framebuffer_state {
    volatile uint32_t *vram;
    uint32_t *backbuf;
    uint64_t width;
    uint64_t height;
    uint64_t pitch_pixels;
    uint64_t pitch_bytes;
    uint64_t vram_virt;
    uint64_t vram_phys;
    uint32_t bpp;

    uint8_t red_mask_size;
    uint8_t red_mask_shift;

    uint8_t green_mask_size;
    uint8_t green_mask_shift;

    uint8_t blue_mask_size;
    uint8_t blue_mask_shift;

    bool initialized;
};

static struct framebuffer_state fb_state;

/*
 * Minimal 5x7 bitmap font.
 *
 * First 10 entries: digits 0-9
 * Next 26 entries: letters A-Z
 *
 * Each row contains five pixels.
 */
static const uint8_t font[36][7] = {
    /* 0 */
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E},
    /* 1 */
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
    /* 2 */
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F},
    /* 3 */
    {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E},
    /* 4 */
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02},
    /* 5 */
    {0x1F,0x10,0x10,0x1E,0x01,0x01,0x1E},
    /* 6 */
    {0x0E,0x10,0x10,0x1E,0x11,0x11,0x0E},
    /* 7 */
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
    /* 8 */
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E},
    /* 9 */
    {0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E},

    /* A */
    {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11},
    /* B */
    {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E},
    /* C */
    {0x0F,0x10,0x10,0x10,0x10,0x10,0x0F},
    /* D */
    {0x1E,0x11,0x11,0x11,0x11,0x11,0x1E},
    /* E */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F},
    /* F */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10},
    /* G */
    {0x0F,0x10,0x10,0x17,0x11,0x11,0x0F},
    /* H */
    {0x11,0x11,0x11,0x1F,0x11,0x11,0x11},
    /* I */
    {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E},
    /* J */
    {0x07,0x02,0x02,0x02,0x12,0x12,0x0C},
    /* K */
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11},
    /* L */
    {0x10,0x10,0x10,0x10,0x10,0x10,0x1F},
    /* M */
    {0x11,0x1B,0x15,0x15,0x11,0x11,0x11},
    /* N */
    {0x11,0x19,0x15,0x13,0x11,0x11,0x11},
    /* O */
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E},
    /* P */
    {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10},
    /* Q */
    {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D},
    /* R */
    {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11},
    /* S */
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E},
    /* T */
    {0x1F,0x04,0x04,0x04,0x04,0x04,0x04},
    /* U */
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0E},
    /* V */
    {0x11,0x11,0x11,0x11,0x11,0x0A,0x04},
    /* W */
    {0x11,0x11,0x11,0x15,0x15,0x15,0x0A},
    /* X */
    {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11},
    /* Y */
    {0x11,0x11,0x0A,0x04,0x04,0x04,0x04},
    /* Z */
    {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}
};

/* Lowercase letters a-z. */
static const uint8_t lowercase_font[26][7] = {
    /* a */
    {0x00,0x0E,0x01,0x0F,0x11,0x13,0x0D},
    /* b */
    {0x10,0x10,0x1E,0x11,0x11,0x11,0x1E},
    /* c */
    {0x00,0x0E,0x10,0x10,0x10,0x11,0x0E},
    /* d */
    {0x01,0x01,0x0F,0x11,0x11,0x13,0x0D},
    /* e */
    {0x00,0x0E,0x11,0x1F,0x10,0x11,0x0E},
    /* f */
    {0x06,0x09,0x08,0x1C,0x08,0x08,0x08},
    /* g */
    {0x00,0x0D,0x13,0x11,0x0F,0x01,0x0E},
    /* h */
    {0x10,0x10,0x1E,0x11,0x11,0x11,0x11},
    /* i */
    {0x04,0x00,0x0C,0x04,0x04,0x04,0x0E},
    /* j */
    {0x02,0x00,0x06,0x02,0x02,0x12,0x0C},
    /* k */
    {0x10,0x10,0x12,0x14,0x18,0x14,0x12},
    /* l */
    {0x0C,0x04,0x04,0x04,0x04,0x04,0x0E},
    /* m */
    {0x00,0x1A,0x15,0x15,0x15,0x15,0x15},
    /* n */
    {0x00,0x1E,0x11,0x11,0x11,0x11,0x11},
    /* o */
    {0x00,0x0E,0x11,0x11,0x11,0x11,0x0E},
    /* p */
    {0x00,0x1E,0x11,0x11,0x1E,0x10,0x10},
    /* q */
    {0x00,0x0F,0x11,0x11,0x0F,0x01,0x01},
    /* r */
    {0x00,0x16,0x19,0x10,0x10,0x10,0x10},
    /* s */
    {0x00,0x0F,0x10,0x0E,0x01,0x01,0x1E},
    /* t */
    {0x08,0x08,0x1C,0x08,0x08,0x09,0x06},
    /* u */
    {0x00,0x11,0x11,0x11,0x11,0x13,0x0D},
    /* v */
    {0x00,0x11,0x11,0x11,0x0A,0x0A,0x04},
    /* w */
    {0x00,0x11,0x11,0x15,0x15,0x15,0x0A},
    /* x */
    {0x00,0x11,0x0A,0x04,0x0A,0x11,0x00},
    /* y */
    {0x00,0x11,0x11,0x11,0x0F,0x01,0x0E},
    /* z */
    {0x00,0x1F,0x02,0x04,0x08,0x10,0x1F}
};

/* Convert an 8-bit color channel to the framebuffer's channel layout. */
static uint32_t scale_channel(
    uint8_t value,
    uint8_t mask_size,
    uint8_t mask_shift
) {
    uint64_t maximum = ((uint64_t)1 << mask_size) - 1;

    uint64_t scaled =
        ((uint64_t)value * maximum + 127) / 255;

    return (uint32_t)(scaled << mask_shift);
}

/* Convert 0xRRGGBB into the framebuffer's actual pixel format. */
static uint32_t pack_color(uint32_t rgb)
{
    uint8_t red   = (rgb >> 16) & 0xFF;
    uint8_t green = (rgb >> 8)  & 0xFF;
    uint8_t blue  = rgb & 0xFF;

    return
        scale_channel(red,
                      fb_state.red_mask_size,
                      fb_state.red_mask_shift)
        |
        scale_channel(green,
                      fb_state.green_mask_size,
                      fb_state.green_mask_shift)
        |
        scale_channel(blue,
                      fb_state.blue_mask_size,
                      fb_state.blue_mask_shift);
}

/* Write one pixel, checking screen boundaries. */
static void put_pixel(
    uint64_t x,
    uint64_t y,
    uint32_t color
) {
    if (!fb_state.initialized ||
        x >= fb_state.width ||
        y >= fb_state.height) {
        return;
    }

    uint64_t idx = y * fb_state.pitch_pixels + x;
    if (fb_state.backbuf != NULL) {
        fb_state.backbuf[idx] = color;
    }
    fb_state.vram[idx] = color;
}

/* Initialize the framebuffer using Limine's response. */

static void blit_row_to_vram(uint64_t y, uint64_t x, uint64_t width)
{
    if (fb_state.backbuf == NULL || width == 0) {
        return;
    }

    uint64_t offset = y * fb_state.pitch_pixels + x;
    const uint32_t *src = &fb_state.backbuf[offset];
    volatile uint32_t *dst = &fb_state.vram[offset];

    uint64_t i = 0;
    if ((((uintptr_t)dst & 7U) == 0) && (((uintptr_t)src & 7U) == 0)) {
        const uint64_t *src64 = (const uint64_t *)src;
        volatile uint64_t *dst64 = (volatile uint64_t *)dst;
        uint64_t pairs = width / 2U;
        for (uint64_t p = 0; p < pairs; p++) {
            dst64[p] = src64[p];
        }
        i = pairs * 2U;
    }

    for (; i < width; i++) {
        dst[i] = src[i];
    }
}

static void blit_rect_to_vram(uint64_t x, uint64_t y, uint64_t width, uint64_t height)
{
    if (fb_state.backbuf == NULL || width == 0 || height == 0) {
        return;
    }
    for (uint64_t row = 0; row < height; row++) {
        blit_row_to_vram(y + row, x, width);
    }
}

bool framebuffer_enable_backbuffer(void)
{
    if (!fb_state.initialized || fb_state.backbuf != NULL || !heap_is_initialized()) {
        return fb_state.backbuf != NULL;
    }

    uint64_t total_pixels = fb_state.height * fb_state.pitch_pixels;
    if (total_pixels > (32ULL * 1024ULL * 1024ULL) / sizeof(uint32_t)) {
        return false;
    }

    uint32_t *buf = (uint32_t *)kmalloc((size_t)(total_pixels * sizeof(uint32_t)));
    if (buf == NULL) {
        return false;
    }

    /* One-time copy of early boot pixels from VRAM into cached RAM backbuffer. */
    for (uint64_t i = 0; i < total_pixels; i++) {
        buf[i] = fb_state.vram[i];
    }

    fb_state.backbuf = buf;
    return true;
}

bool framebuffer_has_backbuffer(void)
{
    return fb_state.initialized && fb_state.backbuf != NULL;
}

bool framebuffer_init(struct limine_framebuffer *fb)
{
    fb_state.initialized = false;

    if (fb == NULL || fb->address == NULL) {
        return false;
    }

    if (fb->memory_model != LIMINE_FRAMEBUFFER_RGB ||
        fb->bpp != 32 ||
        fb->width == 0 ||
        fb->height == 0) {
        return false;
    }

    if (fb->width > UINT64_MAX / 4 ||
        fb->pitch < fb->width * 4 ||
        fb->pitch % 4 != 0) {
        return false;
    }

    if (fb->red_mask_size == 0 ||
        fb->green_mask_size == 0 ||
        fb->blue_mask_size == 0 ||
        fb->red_mask_size > 16 ||
        fb->green_mask_size > 16 ||
        fb->blue_mask_size > 16 ||
        fb->red_mask_shift + fb->red_mask_size > 32 ||
        fb->green_mask_shift + fb->green_mask_size > 32 ||
        fb->blue_mask_shift + fb->blue_mask_size > 32) {
        return false;
    }

    fb_state.vram = (volatile uint32_t *)fb->address;
    fb_state.backbuf = NULL;
    fb_state.width = fb->width;
    fb_state.height = fb->height;
    fb_state.pitch_pixels = fb->pitch / 4;
    fb_state.pitch_bytes = fb->pitch;
    fb_state.vram_virt = (uint64_t)(uintptr_t)fb->address;
    fb_state.vram_phys = 0ULL;
    fb_state.bpp = fb->bpp;

    fb_state.red_mask_size = fb->red_mask_size;
    fb_state.red_mask_shift = fb->red_mask_shift;

    fb_state.green_mask_size = fb->green_mask_size;
    fb_state.green_mask_shift = fb->green_mask_shift;

    fb_state.blue_mask_size = fb->blue_mask_size;
    fb_state.blue_mask_shift = fb->blue_mask_shift;

    fb_state.initialized = true;

    return true;
}

/* Fill a rectangular region. */
void framebuffer_fill_rect(
    uint64_t x,
    uint64_t y,
    uint64_t width,
    uint64_t height,
    uint32_t rgb
) {
    if (!fb_state.initialized ||
        x >= fb_state.width ||
        y >= fb_state.height) {
        return;
    }

    if (width > fb_state.width - x) {
        width = fb_state.width - x;
    }

    if (height > fb_state.height - y) {
        height = fb_state.height - y;
    }

    uint32_t color = pack_color(rgb);

    for (uint64_t row = y; row < y + height; row++) {
        for (uint64_t col = x; col < x + width; col++) {
            put_pixel(col, row, color);
        }
    }
}

/* Clear the entire screen. */
void framebuffer_clear(uint32_t rgb)
{
    framebuffer_fill_rect(
        0, 0,
        fb_state.width,
        fb_state.height,
        rgb
    );
}

/* Return a bitmap for one character. */
static const uint8_t *get_glyph(char c)
{
    static const uint8_t blank[7] = {
        0, 0, 0, 0, 0, 0, 0
    };

    static const uint8_t dot[7] = {
        0, 0, 0, 0, 0, 0x04, 0x04
    };

    static const uint8_t colon[7] = {
        0, 0x04, 0x04, 0, 0x04, 0x04, 0
    };

    static const uint8_t dash[7] = {
        0, 0, 0, 0x1F, 0, 0, 0
    };

    static const uint8_t slash[7] = {
        0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10
    };

    static const uint8_t question[7] = {
        0x0E, 0x11, 0x01, 0x02, 0x04, 0, 0x04
    };

    static const uint8_t exclamation[7] = {
        0x04, 0x04, 0x04, 0x04, 0x04, 0, 0x04
    };

    static const uint8_t left_bracket[7] = {
        0x0E, 0x08, 0x08, 0x08, 0x08, 0x08, 0x0E
    };

    static const uint8_t right_bracket[7] = {
        0x0E, 0x02, 0x02, 0x02, 0x02, 0x02, 0x0E
    };

    static const uint8_t comma[7] = {
        0, 0, 0, 0, 0, 0x04, 0x08
    };
    static const uint8_t semicolon[7] = {
        0, 0x04, 0x04, 0, 0x04, 0x04, 0x08
    };
    static const uint8_t underscore[7] = {
        0, 0, 0, 0, 0, 0, 0x1F
    };
    static const uint8_t equals[7] = {
        0, 0x1F, 0, 0x1F, 0, 0, 0
    };
    static const uint8_t plus[7] = {
        0, 0x04, 0x04, 0x1F, 0x04, 0x04, 0
    };
    static const uint8_t asterisk[7] = {
        0, 0x15, 0x0E, 0x1F, 0x0E, 0x15, 0
    };
    static const uint8_t left_parenthesis[7] = {
        0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02
    };
    static const uint8_t right_parenthesis[7] = {
        0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08
    };
    static const uint8_t less_than[7] = {
        0x02, 0x04, 0x08, 0x10, 0x08, 0x04, 0x02
    };
    static const uint8_t greater_than[7] = {
        0x08, 0x04, 0x02, 0x01, 0x02, 0x04, 0x08
    };
    static const uint8_t quote[7] = {
        0x0A, 0x0A, 0x04, 0, 0, 0, 0
    };
    static const uint8_t apostrophe[7] = {
        0x04, 0x04, 0x02, 0, 0, 0, 0
    };
    static const uint8_t pipe[7] = {
        0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04
    };
    static const uint8_t hash[7] = {
        0x0A, 0x0A, 0x1F, 0x0A, 0x1F, 0x0A, 0x0A
    };
    static const uint8_t at_sign[7] = {
        0x0E, 0x11, 0x17, 0x15, 0x17, 0x10, 0x0E
    };
    static const uint8_t dollar[7] = {
        0x04, 0x0F, 0x14, 0x0E, 0x05, 0x1E, 0x04
    };
    static const uint8_t percent[7] = {
        0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13
    };
    static const uint8_t caret[7] = {
        0x04, 0x0A, 0x11, 0x00, 0x00, 0x00, 0x00
    };
    static const uint8_t ampersand[7] = {
        0x0C, 0x12, 0x14, 0x08, 0x15, 0x12, 0x0D
    };
    static const uint8_t backslash[7] = {
        0x10, 0x10, 0x08, 0x04, 0x02, 0x01, 0x01
    };
    static const uint8_t left_brace[7] = {
        0x02, 0x04, 0x04, 0x08, 0x04, 0x04, 0x02
    };
    static const uint8_t right_brace[7] = {
        0x08, 0x04, 0x04, 0x02, 0x04, 0x04, 0x08
    };
    static const uint8_t tilde[7] = {
        0x00, 0x08, 0x15, 0x02, 0x00, 0x00, 0x00
    };
    static const uint8_t backtick[7] = {
        0x08, 0x04, 0x02, 0x00, 0x00, 0x00, 0x00
    };

    if (c == ' ') {
        return blank;
    }

    if (c >= '0' && c <= '9') {
        return font[c - '0'];
    }

    /* Preserve lowercase characters. */
    if (c >= 'a' && c <= 'z') {
        return lowercase_font[c - 'a'];
    }

    if (c >= 'A' && c <= 'Z') {
        return font[10 + c - 'A'];
    }

    switch (c) {
        case '.': return dot;
        case ':': return colon;
        case '-': return dash;
        case '/': return slash;
        case '?': return question;
        case '!': return exclamation;
        case '[': return left_bracket;
        case ']': return right_bracket;
        case ',': return comma;
        case ';': return semicolon;
        case '_': return underscore;
        case '=': return equals;
        case '+': return plus;
        case '*': return asterisk;
        case '(': return left_parenthesis;
        case ')': return right_parenthesis;
        case '<': return less_than;
        case '>': return greater_than;
        case '"': return quote;
        case '\'': return apostrophe;
        case '|': return pipe;
        case '#': return hash;
        case '@': return at_sign;
        case '$': return dollar;
        case '%': return percent;
        case '^': return caret;
        case '&': return ampersand;
        case '\\': return backslash;
        case '{': return left_brace;
        case '}': return right_brace;
        case '~': return tilde;
        case '`': return backtick;

        default: return question;
    }
}

/* Draw one scaled character. */
static void draw_char(
    uint64_t x,
    uint64_t y,
    char c,
    uint32_t color,
    uint32_t scale
) {
    const uint8_t *glyph = get_glyph(c);
    uint32_t pixel = pack_color(color);

    for (uint32_t row = 0; row < FONT_HEIGHT; row++) {
        for (uint32_t col = 0; col < FONT_WIDTH; col++) {

            if ((glyph[row] & (1u << (4 - col))) == 0) {
                continue;
            }

            for (uint32_t sy = 0; sy < scale; sy++) {
                for (uint32_t sx = 0; sx < scale; sx++) {
                    put_pixel(
                        x + col * scale + sx,
                        y + row * scale + sy,
                        pixel
                    );
                }
            }
        }
    }
}

/* Draw a string at a specified screen position. */
void framebuffer_draw_text(
    uint64_t x,
    uint64_t y,
    const char *text,
    uint32_t rgb,
    uint32_t scale
) {
    if (!fb_state.initialized ||
        text == NULL ||
        scale == 0 ||
        scale > 8) {
        return;
    }

    uint64_t origin_x = x;
    uint64_t advance = 6 * scale;
    uint64_t line_height = 9 * scale;

    for (; *text != '\0'; text++) {
        char c = *text;

        if (c == '\r') {
            continue;
        }

        if (c == '\n') {
            x = origin_x;
            y += line_height;
            continue;
        }

        if (x > fb_state.width ||
            5 * scale > fb_state.width - x) {
            x = origin_x;
            y += line_height;
        }

        if (y > fb_state.height ||
            7 * scale > fb_state.height - y) {
            return;
        }

        draw_char(x, y, c, rgb, scale);
        x += advance;
    }
}

bool framebuffer_is_initialized(void)
{
    return fb_state.initialized;
}

uint64_t framebuffer_get_width(void)
{
    return fb_state.width;
}

uint64_t framebuffer_get_height(void)
{
    return fb_state.height;
}

/*
 * Scroll a rectangular framebuffer region upwards.
 * The vacated rows are filled with the background color.
 */
void framebuffer_scroll_region(
    uint64_t x,
    uint64_t y,
    uint64_t width,
    uint64_t height,
    uint64_t rows,
    uint32_t background
) {
    if (!fb_state.initialized ||
        x >= fb_state.width ||
        y >= fb_state.height ||
        rows == 0) {
        return;
    }

    if (width > fb_state.width - x) {
        width = fb_state.width - x;
    }
    if (height > fb_state.height - y) {
        height = fb_state.height - y;
    }
    if (width == 0 || height == 0) {
        return;
    }

    if (rows >= height) {
        framebuffer_fill_rect(x, y, width, height, background);
        return;
    }

    uint64_t copy_rows = height - rows;
    uint32_t bg_packed = pack_color(background);

    if (fb_state.backbuf != NULL) {
        size_t row_bytes = (size_t)(width * sizeof(uint32_t));
        for (uint64_t row = 0; row < copy_rows; row++) {
            uint32_t *dst = &fb_state.backbuf[(y + row) * fb_state.pitch_pixels + x];
            const uint32_t *src = &fb_state.backbuf[(y + row + rows) * fb_state.pitch_pixels + x];
            memmove(dst, src, row_bytes);
        }
        for (uint64_t row = copy_rows; row < height; row++) {
            uint32_t *dst = &fb_state.backbuf[(y + row) * fb_state.pitch_pixels + x];
            for (uint64_t col = 0; col < width; col++) {
                dst[col] = bg_packed;
            }
        }
        blit_rect_to_vram(x, y, width, height);
        return;
    }

    for (uint64_t row = 0; row < copy_rows; row++) {
        for (uint64_t col = 0; col < width; col++) {
            uint64_t destination = (y + row) * fb_state.pitch_pixels + x + col;
            uint64_t source = (y + row + rows) * fb_state.pitch_pixels + x + col;
            fb_state.vram[destination] = fb_state.vram[source];
        }
    }

    framebuffer_fill_rect(x, y + height - rows, width, rows, background);
}

static const uint8_t *lookup_aa_glyph(uint32_t codepoint)
{
    if (codepoint >= CONSOLE_FONT_ASCII_FIRST &&
        codepoint <= CONSOLE_FONT_ASCII_LAST) {
        return console_font_ascii[codepoint - CONSOLE_FONT_ASCII_FIRST];
    }

    for (uint32_t i = 0; i < CONSOLE_FONT_EXTRA_COUNT; i++) {
        if (console_font_extra[i].codepoint == codepoint) {
            return console_font_extra[i].alpha;
        }
    }

    return console_font_ascii['?' - CONSOLE_FONT_ASCII_FIRST];
}

void framebuffer_draw_glyph_aa(
    uint64_t x,
    uint64_t y,
    uint32_t codepoint,
    uint32_t fg_rgb,
    uint32_t bg_rgb
)
{
    if (!fb_state.initialized ||
        x + CONSOLE_FONT_WIDTH > fb_state.width ||
        y + CONSOLE_FONT_HEIGHT > fb_state.height) {
        return;
    }

    const uint8_t *alpha = lookup_aa_glyph(codepoint);
    uint32_t fg_r = (fg_rgb >> 16) & 0xFFU;
    uint32_t fg_g = (fg_rgb >> 8) & 0xFFU;
    uint32_t fg_b = fg_rgb & 0xFFU;
    uint32_t bg_r = (bg_rgb >> 16) & 0xFFU;
    uint32_t bg_g = (bg_rgb >> 8) & 0xFFU;
    uint32_t bg_b = bg_rgb & 0xFFU;
    uint32_t fg_packed = pack_color(fg_rgb);
    uint32_t bg_packed = pack_color(bg_rgb);

    for (uint32_t row = 0; row < CONSOLE_FONT_HEIGHT; row++) {
        uint64_t row_off = (y + row) * fb_state.pitch_pixels + x;
        uint32_t *bb = (fb_state.backbuf != NULL) ? &fb_state.backbuf[row_off] : NULL;
        volatile uint32_t *vram = &fb_state.vram[row_off];
        const uint8_t *src = &alpha[row * CONSOLE_FONT_WIDTH];
        for (uint32_t col = 0; col < CONSOLE_FONT_WIDTH; col++) {
            uint32_t a = src[col];
            uint32_t px;
            if (a == 0U) {
                px = bg_packed;
            } else if (a == 255U) {
                px = fg_packed;
            } else {
                uint32_t inv = 255U - a;
                uint32_t r = (fg_r * a + bg_r * inv + 127U) / 255U;
                uint32_t g = (fg_g * a + bg_g * inv + 127U) / 255U;
                uint32_t b = (fg_b * a + bg_b * inv + 127U) / 255U;
                px = pack_color((r << 16) | (g << 8) | b);
            }
            if (bb != NULL) { bb[col] = px; }
            vram[col] = px;
        }
    }
}

uint32_t framebuffer_font_width(void)
{
    return CONSOLE_FONT_WIDTH;
}

uint32_t framebuffer_font_height(void)
{
    return CONSOLE_FONT_HEIGHT;
}


uint64_t framebuffer_get_phys_base(void)
{
    if (!fb_state.initialized) { return 0ULL; }
    if (fb_state.vram_phys == 0ULL && vmm_is_initialized()) {
        uint64_t phys = 0ULL;
        if (vmm_translate(vmm_kernel_space(), fb_state.vram_virt, &phys)) {
            fb_state.vram_phys = phys;
        }
    }
    return fb_state.vram_phys;
}

uint64_t framebuffer_get_size_bytes(void)
{
    if (!fb_state.initialized) { return 0ULL; }
    return fb_state.pitch_bytes * fb_state.height;
}

bool framebuffer_get_info(struct eagleos_fb_info *out)
{
    if (!fb_state.initialized || out == NULL) { return false; }
    memset(out, 0, sizeof(*out));
    out->width       = (uint32_t)fb_state.width;
    out->height      = (uint32_t)fb_state.height;
    out->pitch       = (uint32_t)fb_state.pitch_bytes;
    out->bpp         = fb_state.bpp;
    out->size        = (uint32_t)(fb_state.pitch_bytes * fb_state.height);
    out->red_shift   = fb_state.red_mask_shift;
    out->red_size    = fb_state.red_mask_size;
    out->green_shift = fb_state.green_mask_shift;
    out->green_size  = fb_state.green_mask_size;
    out->blue_shift  = fb_state.blue_mask_shift;
    out->blue_size   = fb_state.blue_mask_size;
    return true;
}

void framebuffer_refresh_from_backbuffer(void)
{
    if (!fb_state.initialized || fb_state.backbuf == NULL) { return; }
    blit_rect_to_vram(0ULL, 0ULL, fb_state.width, fb_state.height);
}
